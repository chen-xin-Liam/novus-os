//! `backup` command (nsh): system snapshot, selective directory backup,
//! verification, listing and restore on top of `crate::backup`.

use super::{Cmd, Sink, Shell, Stdin};
use crate::backup::{self, BackupError, BackupKind, CreateStats, RestoreStats};
use crate::backup_fs::SysFs;

const PATH_MAX: usize = 256;

fn puts(out: &mut dyn Sink, s: &str) {
    out.write(s.as_bytes());
}

fn put_u64(out: &mut dyn Sink, mut v: u64) {
    let mut b = [0u8; 20];
    let mut n = 0usize;
    loop {
        b[19 - n] = b'0' + (v % 10) as u8;
        n += 1;
        v /= 10;
        if v == 0 {
            break;
        }
    }
    out.write(&b[20 - n..]);
}

fn put_hex(out: &mut dyn Sink, bytes: &[u8]) {
    const HEX: &[u8; 16] = b"0123456789abcdef";
    let mut line = [0u8; 128];
    let mut n = 0usize;
    for &b in bytes {
        if n + 2 > line.len() {
            out.write(&line[..n]);
            n = 0;
        }
        line[n] = HEX[(b >> 4) as usize];
        line[n + 1] = HEX[(b & 0xf) as usize];
        n += 2;
    }
    if n > 0 {
        out.write(&line[..n]);
    }
}

#[derive(Clone, Copy)]
struct PArg {
    b: [u8; PATH_MAX],
    len: usize,
}

impl PArg {
    fn empty() -> PArg {
        PArg { b: [0; PATH_MAX], len: 0 }
    }

    fn as_str(&self) -> &str {
        core::str::from_utf8(&self.b[..self.len]).unwrap_or("")
    }

    fn resolve(shell: &Shell, arg: &[u8]) -> Option<PArg> {
        let mut p = PArg::empty();
        let n = shell.abs_path(arg, &mut p.b);
        if n == 0 || n >= PATH_MAX {
            return None;
        }
        p.len = n;
        Some(p)
    }

    fn literal(s: &str) -> Option<PArg> {
        let bytes = s.as_bytes();
        if bytes.is_empty() || bytes.len() >= PATH_MAX {
            return None;
        }
        let mut p = PArg::empty();
        p.b[..bytes.len()].copy_from_slice(bytes);
        p.len = bytes.len();
        Some(p)
    }
}

fn usage(out: &mut dyn Sink) {
    puts(out,
        "Usage: backup COMMAND [ARGS]\n\
         System backup, verification and restore tool (NVBK1 archive format).\n\
           backup snapshot [FILE]              whole-machine file snapshot\n\
                                               (default /Novus/backups/snapshot.nvbk)\n\
           backup create [--dest FILE] PATH... selective backup of files/directories\n\
           backup create --full [--dest FILE]  whole-machine snapshot\n\
           backup dir ARCHIVE PATH...          selective backup to ARCHIVE\n\
           backup verify ARCHIVE               verify archive and every file digest\n\
           backup info ARCHIVE                 same verification summary as verify\n\
           backup list ARCHIVE                 list entries (archive is verified too)\n\
           backup restore ARCHIVE [--root DIR] [--path PREFIX]\n\
                                               verify then restore (default root /)\n\
           backup --help | --version\n\
         Whole-machine snapshots skip /proc /dev /sys /tmp /run /media and\n\
         /Novus/backups. Restores stage each file in a .nvbk-tmp sibling and\n\
         rename it only after its content hash matches.\n");
}

fn err_prefix(out: &mut dyn Sink, e: BackupError) {
    puts(out, "backup: error: ");
    puts(out, e.text());
    puts(out, "\n");
}

fn print_created(out: &mut dyn Sink, dest: &PArg, kind: BackupKind, st: &CreateStats) {
    puts(out, "backup: created ");
    puts(out, dest.as_str());
    puts(out, " (");
    puts(out, kind.text());
    puts(out, ", ");
    put_u64(out, st.files);
    puts(out, " files, ");
    put_u64(out, st.dirs);
    puts(out, " dirs, ");
    put_u64(out, st.data_bytes);
    puts(out, " bytes, ");
    put_u64(out, st.archive_bytes);
    puts(out, " bytes archive)\n");
}

fn do_verify(out: &mut dyn Sink, archive: &PArg) -> i32 {
    let mut fs = SysFs;
    match backup::verify_backup(&mut fs, archive.as_str()) {
        Ok(info) => {
            puts(out, "backup: verified ");
            puts(out, archive.as_str());
            puts(out, " (");
            puts(out, info.kind.text());
            puts(out, ", ");
            put_u64(out, info.files);
            puts(out, " files, ");
            put_u64(out, info.dirs);
            puts(out, " dirs, ");
            put_u64(out, info.data_bytes);
            puts(out, " bytes, sha256 ");
            put_hex(out, &info.digest);
            puts(out, ")\n");
            0
        }
        Err(e) => {
            err_prefix(out, e);
            1
        }
    }
}

pub fn cmd_backup(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    if cmd.argc < 2 {
        usage(out);
        return 2;
    }
    let sub = cmd.argv[1];
    if sub == b"--help" || sub == b"-h" || sub == b"help" {
        usage(out);
        return 0;
    }
    if sub == b"--version" || sub == b"-V" {
        puts(out, "backup (Novus OS nsh) 1.0\n");
        return 0;
    }
    if sub == b"snapshot" {
        if cmd.argc > 3 {
            puts(out, "backup: snapshot takes at most one FILE argument\n");
            return 2;
        }
        let dest = if cmd.argc == 3 {
            match PArg::resolve(shell, cmd.argv[2]) {
                Some(p) => p,
                None => {
                    puts(out, "backup: error: invalid path\n");
                    return 1;
                }
            }
        } else {
            match PArg::literal("/Novus/backups/snapshot.nvbk") {
                Some(p) => p,
                None => return 1,
            }
        };
        let mut fs = SysFs;
        match backup::create_snapshot(&mut fs, dest.as_str(), BackupKind::Full, &[]) {
            Ok(st) => {
                print_created(out, &dest, BackupKind::Full, &st);
                0
            }
            Err(e) => {
                err_prefix(out, e);
                1
            }
        }
    } else if sub == b"create" || sub == b"dir" {
        let direct_archive = sub == b"dir";
        let mut dest: Option<PArg> = None;
        let mut full = false;
        let mut srcs = [PArg::empty(); 32];
        let mut nsrc = 0usize;
        let mut i = 2usize;
        if direct_archive {
            if cmd.argc < 4 {
                puts(out, "backup: usage: backup dir ARCHIVE PATH...\n");
                return 2;
            }
            dest = match PArg::resolve(shell, cmd.argv[2]) {
                Some(p) => Some(p),
                None => {
                    puts(out, "backup: error: invalid archive path\n");
                    return 1;
                }
            };
            i = 3;
        }
        while i < cmd.argc {
            let a = cmd.argv[i];
            if a == b"--full" {
                full = true;
                i += 1;
                continue;
            }
            if a.starts_with(b"--dest=") {
                dest = match PArg::resolve(shell, &a[7..]) {
                    Some(p) => Some(p),
                    None => {
                        puts(out, "backup: error: invalid archive path\n");
                        return 1;
                    }
                };
                i += 1;
                continue;
            }
            if a == b"--dest" {
                if i + 1 >= cmd.argc {
                    puts(out, "backup: --dest requires a file\n");
                    return 2;
                }
                dest = match PArg::resolve(shell, cmd.argv[i + 1]) {
                    Some(p) => Some(p),
                    None => {
                        puts(out, "backup: error: invalid archive path\n");
                        return 1;
                    }
                };
                i += 2;
                continue;
            }
            if a == b"--help" || a == b"-h" {
                usage(out);
                return 0;
            }
            if a.len() > 1 && a[0] == b'-' {
                puts(out, "backup: unknown option '");
                out.write(a);
                puts(out, "'\n");
                return 2;
            }
            if nsrc >= srcs.len() {
                puts(out, "backup: too many source paths (max 32)\n");
                return 2;
            }
            match PArg::resolve(shell, a) {
                Some(p) => {
                    srcs[nsrc] = p;
                    nsrc += 1;
                }
                None => {
                    puts(out, "backup: error: invalid source path\n");
                    return 1;
                }
            }
            i += 1;
        }
        let kind = if full { BackupKind::Full } else { BackupKind::Selective };
        if full && nsrc > 0 {
            puts(out, "backup: --full does not take source paths\n");
            return 2;
        }
        if !full && nsrc == 0 {
            puts(out, "backup: need source paths or --full\n");
            return 2;
        }
        let dest = match dest {
            Some(p) => p,
            None => match PArg::literal("/Novus/backups/backup.nvbk") {
                Some(p) => p,
                None => return 1,
            },
        };
        let mut refs: [&str; 32] = [""; 32];
        for j in 0..nsrc {
            refs[j] = srcs[j].as_str();
        }
        let mut fs = SysFs;
        match backup::create_snapshot(&mut fs, dest.as_str(), kind, &refs[..nsrc]) {
            Ok(st) => {
                print_created(out, &dest, kind, &st);
                0
            }
            Err(e) => {
                err_prefix(out, e);
                1
            }
        }
    } else if sub == b"verify" || sub == b"info" {
        if cmd.argc != 3 {
            puts(out, "backup: usage: backup verify ARCHIVE\n");
            return 2;
        }
        let Some(archive) = PArg::resolve(shell, cmd.argv[2]) else {
            puts(out, "backup: error: invalid archive path\n");
            return 1;
        };
        do_verify(out, &archive)
    } else if sub == b"list" {
        if cmd.argc != 3 {
            puts(out, "backup: usage: backup list ARCHIVE\n");
            return 2;
        }
        let Some(archive) = PArg::resolve(shell, cmd.argv[2]) else {
            puts(out, "backup: error: invalid archive path\n");
            return 1;
        };
        let mut fs = SysFs;
        let res = backup::list_backup(&mut fs, archive.as_str(),
            &mut |is_dir, _mode, size, path| {
                if is_dir {
                    puts(out, "d ");
                } else {
                    puts(out, "- ");
                    put_u64(out, size);
                    puts(out, " ");
                }
                puts(out, path);
                puts(out, "\n");
            });
        match res {
            Ok(info) => {
                puts(out, "backup: ");
                put_u64(out, info.entries);
                puts(out, " entries (");
                put_u64(out, info.files);
                puts(out, " files, ");
                put_u64(out, info.dirs);
                puts(out, " dirs, ");
                puts(out, info.kind.text());
                puts(out, ")\n");
                0
            }
            Err(e) => {
                err_prefix(out, e);
                1
            }
        }
    } else if sub == b"restore" {
        if cmd.argc < 3 {
            puts(out, "backup: usage: backup restore ARCHIVE [--root DIR] [--path PREFIX]\n");
            return 2;
        }
        let mut archive: Option<PArg> = None;
        let mut root_p: Option<PArg> = None;
        let mut only: Option<PArg> = None;
        let mut i = 2usize;
        while i < cmd.argc {
            let a = cmd.argv[i];
            if a == b"--root" || a == b"--path" {
                if i + 1 >= cmd.argc {
                    puts(out, "backup: ");
                    out.write(a);
                    puts(out, " requires an argument\n");
                    return 2;
                }
                let v = cmd.argv[i + 1];
                if a == b"--root" {
                    root_p = match PArg::resolve(shell, v) {
                        Some(p) => Some(p),
                        None => {
                            puts(out, "backup: error: invalid root path\n");
                            return 1;
                        }
                    };
                } else {
                    only = match PArg::literal(core::str::from_utf8(v).unwrap_or("")) {
                        Some(p) => Some(p),
                        None => {
                            puts(out, "backup: error: invalid prefix\n");
                            return 1;
                        }
                    };
                }
                i += 2;
                continue;
            }
            if a.starts_with(b"--root=") || a.starts_with(b"--path=") {
                let is_root = a.starts_with(b"--root=");
                let v = &a[7..];
                if is_root {
                    root_p = match PArg::resolve(shell, v) {
                        Some(p) => Some(p),
                        None => {
                            puts(out, "backup: error: invalid root path\n");
                            return 1;
                        }
                    };
                } else {
                    only = match PArg::literal(core::str::from_utf8(v).unwrap_or("")) {
                        Some(p) => Some(p),
                        None => {
                            puts(out, "backup: error: invalid prefix\n");
                            return 1;
                        }
                    };
                }
                i += 1;
                continue;
            }
            if a == b"--help" || a == b"-h" {
                usage(out);
                return 0;
            }
            if a.len() > 1 && a[0] == b'-' {
                puts(out, "backup: unknown option '");
                out.write(a);
                puts(out, "'\n");
                return 2;
            }
            if archive.is_some() {
                puts(out, "backup: unexpected argument '");
                out.write(a);
                puts(out, "'\n");
                return 2;
            }
            archive = match PArg::resolve(shell, a) {
                Some(p) => Some(p),
                None => {
                    puts(out, "backup: error: invalid archive path\n");
                    return 1;
                }
            };
            i += 1;
        }
        let Some(archive) = archive else {
            puts(out, "backup: usage: backup restore ARCHIVE [--root DIR] [--path PREFIX]\n");
            return 2;
        };
        let root = match root_p {
            Some(p) => p,
            None => match PArg::literal("/") {
                Some(p) => p,
                None => PArg::empty(),
            },
        };
        let only_s = only.as_ref().map(|p| p.as_str());
        let mut fs = SysFs;
        match backup::restore_backup(&mut fs, archive.as_str(), root.as_str(), only_s) {
            Ok(RestoreStats { files, dirs, bytes }) => {
                puts(out, "backup: restored ");
                puts(out, archive.as_str());
                puts(out, " to ");
                puts(out, root.as_str());
                puts(out, " (");
                put_u64(out, files);
                puts(out, " files, ");
                put_u64(out, dirs);
                puts(out, " dirs, ");
                put_u64(out, bytes);
                puts(out, " bytes");
                if let Some(p) = only_s {
                    puts(out, ", prefix ");
                    puts(out, p);
                }
                puts(out, ")\n");
                0
            }
            Err(e) => {
                err_prefix(out, e);
                1
            }
        }
    } else {
        puts(out, "backup: unknown command '");
        out.write(sub);
        puts(out, "'\n");
        usage(out);
        2
    }
}
