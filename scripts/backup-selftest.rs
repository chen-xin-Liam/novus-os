//! Host-side regression test for the system backup engine (`apps/src/backup.rs`).
//!
//! Drives the real engine through an in-memory `BackupFs` implementation so
//! archive creation, verification, listing, restore, corruption handling,
//! cleanup on write failure and source-change detection all run without a
//! kernel.

#[path = "../apps/src/backup.rs"]
mod backup;

use backup::{
    create_snapshot, list_backup, restore_backup, verify_backup, BackupError, BackupFs,
    BackupKind, CreateStats, FsStat,
};
use std::collections::{BTreeMap, BTreeSet};

#[derive(Default)]
struct MemFs {
    dirs: BTreeSet<String>,
    files: BTreeMap<String, Vec<u8>>,
    read_handles: BTreeMap<u64, (String, usize)>,
    dir_handles: BTreeMap<u64, (Vec<String>, usize)>,
    write_handles: BTreeMap<u64, String>,
    next_handle: u64,
    open_counts: BTreeMap<String, usize>,
    change_on_open: Option<(String, Vec<u8>)>,
    write_budget: Option<usize>,
    deny_write_prefix: Option<String>,
    deny_rename_to: Option<String>,
}

impl MemFs {
    fn new() -> MemFs {
        let mut fs = MemFs::default();
        fs.dirs.insert("/".to_string());
        fs.next_handle = 1;
        fs
    }

    fn add_dir(&mut self, path: &str) {
        let mut cur = String::new();
        for comp in path.split('/') {
            if comp.is_empty() {
                continue;
            }
            cur.push('/');
            cur.push_str(comp);
            self.dirs.insert(cur.clone());
        }
    }

    fn add_file(&mut self, path: &str, data: &[u8]) {
        if let Some((parent, _)) = path.rsplit_once('/') {
            if !parent.is_empty() {
                self.add_dir(parent);
            }
        }
        self.files.insert(path.to_string(), data.to_vec());
    }

    fn parent_is_dir(&self, path: &str) -> bool {
        match path.rsplit_once('/') {
            Some(("", _)) => true,
            Some((p, _)) => self.dirs.contains(p),
            None => false,
        }
    }

    fn alloc(&mut self) -> u64 {
        let h = self.next_handle;
        self.next_handle += 1;
        h
    }

    fn children(&self, dir: &str) -> Vec<String> {
        let mut out = Vec::new();
        let prefix = if dir == "/" { "/".to_string() } else { format!("{dir}/") };
        for d in &self.dirs {
            if d.starts_with(&prefix) && d.len() > prefix.len() {
                let rest = &d[prefix.len()..];
                if !rest.contains('/') {
                    out.push(rest.to_string());
                }
            }
        }
        for f in self.files.keys() {
            if f.starts_with(&prefix) && f.len() > prefix.len() {
                let rest = &f[prefix.len()..];
                if !rest.contains('/') {
                    out.push(rest.to_string());
                }
            }
        }
        out.sort();
        out.dedup();
        out
    }
}

impl BackupFs for MemFs {
    fn stat(&mut self, path: &str) -> Option<FsStat> {
        if self.dirs.contains(path) {
            return Some(FsStat { size: 0, is_dir: true, mode: 0o755 });
        }
        if let Some(data) = self.files.get(path) {
            return Some(FsStat { size: data.len() as u64, is_dir: false, mode: 0o644 });
        }
        None
    }

    fn open_read(&mut self, path: &str) -> Option<u64> {
        if !self.files.contains_key(path) {
            return None;
        }
        let count = {
            let e = self.open_counts.entry(path.to_string()).or_insert(0);
            *e += 1;
            *e
        };
        if count >= 2 {
            if let Some((p, data)) = &self.change_on_open {
                if p == path {
                    self.files.insert(path.to_string(), data.clone());
                }
            }
        }
        let h = self.alloc();
        self.read_handles.insert(h, (path.to_string(), 0));
        Some(h)
    }

    fn read(&mut self, handle: u64, buf: &mut [u8]) -> i64 {
        let Some((path, pos)) = self.read_handles.get(&handle) else { return -1; };
        let path = path.clone();
        let pos = *pos;
        let Some(data) = self.files.get(&path) else { return -1; };
        if pos >= data.len() {
            return 0;
        }
        let n = (data.len() - pos).min(buf.len());
        buf[..n].copy_from_slice(&data[pos..pos + n]);
        if let Some((_, p)) = self.read_handles.get_mut(&handle) {
            *p += n;
        }
        n as i64
    }

    fn open_dir(&mut self, path: &str) -> Option<u64> {
        if !self.dirs.contains(path) {
            return None;
        }
        let list = self.children(path);
        let h = self.alloc();
        self.dir_handles.insert(h, (list, 0));
        Some(h)
    }

    fn read_dir(&mut self, handle: u64, name: &mut [u8]) -> i32 {
        let Some((list, idx)) = self.dir_handles.get_mut(&handle) else { return -1; };
        if *idx >= list.len() {
            return 0;
        }
        let item = list[*idx].clone();
        *idx += 1;
        let n = item.len().min(name.len());
        name[..n].copy_from_slice(&item.as_bytes()[..n]);
        n as i32
    }

    fn open_write(&mut self, path: &str) -> Option<u64> {
        if let Some(prefix) = &self.deny_write_prefix {
            if path.starts_with(prefix) {
                return None;
            }
        }
        if !self.parent_is_dir(path) || self.dirs.contains(path) {
            return None;
        }
        self.files.insert(path.to_string(), Vec::new());
        let h = self.alloc();
        self.write_handles.insert(h, path.to_string());
        Some(h)
    }

    fn write(&mut self, handle: u64, data: &[u8]) -> bool {
        let Some(path) = self.write_handles.get(&handle).cloned() else { return false; };
        if let Some(budget) = &mut self.write_budget {
            if *budget < data.len() {
                *budget = 0;
                return false;
            }
            *budget -= data.len();
        }
        self.files.get_mut(&path).map(|v| v.extend_from_slice(data)).is_some()
    }

    fn sync(&mut self, _handle: u64) {}

    fn close(&mut self, handle: u64) {
        self.read_handles.remove(&handle);
        self.write_handles.remove(&handle);
        self.dir_handles.remove(&handle);
    }

    fn mkdir(&mut self, path: &str) -> bool {
        if self.dirs.contains(path) || self.files.contains_key(path) {
            return false;
        }
        if !self.parent_is_dir(path) {
            return false;
        }
        self.dirs.insert(path.to_string());
        true
    }

    fn unlink(&mut self, path: &str) -> bool {
        self.files.remove(path).is_some()
    }

    fn rename(&mut self, from: &str, to: &str) -> bool {
        if let Some(deny) = &self.deny_rename_to {
            if deny == to {
                return false;
            }
        }
        let Some(data) = self.files.remove(from) else { return false; };
        self.files.insert(to.to_string(), data);
        true
    }
}

struct H {
    checks: usize,
    fails: usize,
    shown: usize,
}

impl H {
    fn new() -> H {
        H { checks: 0, fails: 0, shown: 0 }
    }

    fn check(&mut self, name: &str, ok: bool, detail: &str) {
        self.checks += 1;
        if !ok {
            self.fails += 1;
            if self.shown < 40 {
                self.shown += 1;
                println!("FAIL {}: {}", name, detail);
            }
        }
    }

    fn eq<T: PartialEq + std::fmt::Debug>(&mut self, name: &str, got: T, want: T) {
        let ok = got == want;
        let detail = format!("got {:?}, want {:?}", got, want);
        self.check(name, ok, &detail);
    }

    fn err<T: std::fmt::Debug>(&mut self, name: &str, got: Result<T, BackupError>, want: BackupError) {
        let ok = matches!(got, Err(e) if e == want);
        let detail = format!("got {:?}, want Err({:?})", got, want);
        self.check(name, ok, &detail);
    }
}

fn find_subslice(hay: &[u8], needle: &[u8]) -> Option<usize> {
    if needle.is_empty() || needle.len() > hay.len() {
        return None;
    }
    hay.windows(needle.len()).position(|w| w == needle)
}

fn setup_basic(fs: &mut MemFs) {
    fs.add_file("/Novus/docs/hello.txt", b"hello world");
    let mut big = Vec::new();
    for i in 0..5000u32 {
        big.push((i % 251) as u8);
    }
    fs.add_file("/Novus/docs/big.bin", &big);
    fs.add_file("/Novus/docs/empty", b"");
    fs.add_file("/Novus/docs/中文.txt", "novus 备份".as_bytes());
}

fn test_basic_roundtrip(h: &mut H) {
    let mut fs = MemFs::new();
    setup_basic(&mut fs);
    let st = match create_snapshot(&mut fs, "/out/basic.nvbk", BackupKind::Selective, &["/Novus/docs"]) {
        Ok(s) => s,
        Err(e) => {
            h.check("basic.create", false, &format!("{:?}", e));
            return;
        }
    };
    h.eq("basic.create.files", st.files, 4u64);
    h.eq("basic.create.dirs", st.dirs, 1u64);
    h.eq("basic.create.bytes", st.data_bytes, 11 + 5000 + 0 + "novus 备份".len() as u64);
    h.check("basic.create.archive_bytes", st.archive_bytes > 5000, "archive too small");
    let arc = fs.files.get("/out/basic.nvbk").cloned().unwrap();
    h.eq("basic.create.total_len", arc.len() as u64, st.archive_bytes);

    let info = verify_backup(&mut fs, "/out/basic.nvbk").expect("verify ok");
    h.eq("basic.verify.kind", info.kind, BackupKind::Selective);
    h.eq("basic.verify.entries", info.entries, 5u64);
    h.eq("basic.verify.files", info.files, 4u64);
    h.eq("basic.verify.dirs", info.dirs, 1u64);
    h.eq("basic.verify.bytes", info.data_bytes, st.data_bytes);
    h.eq("basic.verify.archive_bytes", info.archive_bytes, st.archive_bytes);
    h.check("basic.verify.digest_nonzero", info.digest != [0u8; 32], "zero digest");

    let mut listed: Vec<(bool, u64, String)> = Vec::new();
    let linfo = list_backup(&mut fs, "/out/basic.nvbk", &mut |is_dir, _mode, size, path| {
        listed.push((is_dir, size, path.to_string()));
    }).expect("list ok");
    h.eq("basic.list.info_entries", linfo.entries, 5u64);
    h.check("basic.list.dir", listed.iter().any(|(d, _, p)| *d && p == "Novus/docs"), "missing dir");
    h.check("basic.list.hello", listed.iter().any(|(d, s, p)| !*d && *s == 11 && p == "Novus/docs/hello.txt"), "missing hello");
    h.check("basic.list.utf8", listed.iter().any(|(d, s, p)| !*d && *s == "novus 备份".len() as u64 && p == "Novus/docs/中文.txt"), "missing utf8 file");
    h.check("basic.list.empty", listed.iter().any(|(d, s, p)| !*d && *s == 0 && p == "Novus/docs/empty"), "missing empty file");

    /* Existing target content is replaced only after the hash matches. */
    fs.add_file("/restore/Novus/docs/hello.txt", b"old content");
    let rs = restore_backup(&mut fs, "/out/basic.nvbk", "/restore", None).expect("restore ok");
    h.eq("basic.restore.files", rs.files, 4u64);
    h.eq("basic.restore.dirs", rs.dirs, 1u64);
    h.eq("basic.restore.bytes", rs.bytes, st.data_bytes);
    h.eq("basic.restore.hello", fs.files.get("/restore/Novus/docs/hello.txt").cloned().unwrap(), b"hello world".to_vec());
    h.eq("basic.restore.empty_len", fs.files.get("/restore/Novus/docs/empty").map(|v| v.len()), Some(0usize));
    h.eq("basic.restore.big_len", fs.files.get("/restore/Novus/docs/big.bin").map(|v| v.len()), Some(5000usize));
    h.eq("basic.restore.utf8", fs.files.get("/restore/Novus/docs/中文.txt").cloned().unwrap(), "novus 备份".as_bytes().to_vec());
    h.check("basic.restore.no_temp", !fs.files.contains_key("/restore/Novus/docs/hello.txt.nvbk-tmp"), "temp left behind");

    /* Single-file prefix selection. */
    let pst = restore_backup(&mut fs, "/out/basic.nvbk", "/pre", Some("Novus/docs/empty")).expect("prefix restore");
    h.eq("basic.prefix.files", pst.files, 1u64);
    h.eq("basic.prefix.dirs", pst.dirs, 0u64);
    h.eq("basic.prefix.bytes", pst.bytes, 0u64);
    h.check("basic.prefix.has_empty", fs.files.contains_key("/pre/Novus/docs/empty"), "missing selected file");
    h.check("basic.prefix.skips_other", !fs.files.contains_key("/pre/Novus/docs/hello.txt"), "unselected restored");
}

fn test_prefix_boundary_and_single_file(h: &mut H) {
    let mut fs = MemFs::new();
    fs.add_file("/b/src/a.txt", b"one");
    fs.add_file("/b/src2/b.txt", b"two");
    let st: CreateStats = create_snapshot(&mut fs, "/o/p.nvbk", BackupKind::Selective, &["/b/src", "/b/src2"]).expect("create");
    h.eq("prefix.create.files", st.files, 2u64);
    h.eq("prefix.create.dirs", st.dirs, 2u64);
    let rs = restore_backup(&mut fs, "/o/p.nvbk", "/r", Some("b/src")).expect("prefix");
    h.eq("prefix.files", rs.files, 1u64);
    h.eq("prefix.dirs", rs.dirs, 1u64);
    h.check("prefix.selected", fs.files.get("/r/b/src/a.txt").map(|v| v.as_slice()) == Some(b"one".as_slice()), "selected missing");
    h.check("prefix.boundary", !fs.dirs.contains("/r/b/src2") && !fs.files.contains_key("/r/b/src2/b.txt"), "src2 leaked");

    /* Single file backup and in-place default root restore. */
    fs.add_file("/etc/conf", b"orig");
    let st2 = create_snapshot(&mut fs, "/o/file.nvbk", BackupKind::Selective, &["/etc/conf"]).expect("single");
    h.eq("single.files", st2.files, 1u64);
    h.eq("single.dirs", st2.dirs, 0u64);
    fs.files.insert("/etc/conf".to_string(), b"broken".to_vec());
    let rs2 = restore_backup(&mut fs, "/o/file.nvbk", "/", None).expect("inplace");
    h.eq("single.restore.files", rs2.files, 1u64);
    h.eq("single.restore.bytes", rs2.bytes, 4u64);
    h.eq("single.restore.content", fs.files.get("/etc/conf").cloned().unwrap(), b"orig".to_vec());
}

fn test_full_snapshot_exclusions(h: &mut H) {
    let mut fs = MemFs::new();
    for d in ["/proc", "/dev", "/sys", "/tmp", "/run", "/media", "/Novus/backups", "/Novus/data", "/etc", "/out"] {
        fs.add_dir(d);
    }
    for (p, data) in [
        ("/proc/cpuinfo", b"proc".as_slice()),
        ("/dev/tty", b"dev"),
        ("/sys/kernel", b"sys"),
        ("/tmp/scratch", b"tmp"),
        ("/run/pid", b"run"),
        ("/media/usb", b"media"),
        ("/Novus/backups/old.nvbk", b"old"),
        ("/Novus/data/keep.txt", b"keep"),
        ("/etc/conf", b"conf"),
        ("/out/other.txt", b"other"),
    ] {
        fs.add_file(p, data);
    }
    let st = create_snapshot(&mut fs, "/out/full.nvbk", BackupKind::Full, &[]).expect("full");
    h.eq("full.dirs", st.dirs, 4u64); /* out, etc, Novus, Novus/data */
    let mut paths: Vec<String> = Vec::new();
    let info = list_backup(&mut fs, "/out/full.nvbk", &mut |_d, _m, _s, p| {
        paths.push(p.to_string());
    }).expect("list full");
    h.eq("full.kind", info.kind, BackupKind::Full);
    for want in ["Novus/data/keep.txt", "etc/conf", "out/other.txt"] {
        h.check(&format!("full.includes.{}", want), paths.iter().any(|p| p == want), &format!("missing {}", want));
    }
    for bad in ["proc/cpuinfo", "dev/tty", "sys/kernel", "tmp/scratch", "run/pid", "media/usb", "Novus/backups/old.nvbk", "out/full.nvbk"] {
        h.check(&format!("full.excludes.{}", bad), !paths.iter().any(|p| p == bad), &format!("leaked {}", bad));
    }
    h.check("full.dest_not_listed", !paths.iter().any(|p| p == "out/full.nvbk"), "dest included");
    let info2 = verify_backup(&mut fs, "/out/full.nvbk").expect("verify full");
    h.eq("full.verify_entries", info2.entries as usize, paths.len());
}

fn test_corruption(h: &mut H) {
    let mut fs = MemFs::new();
    setup_basic(&mut fs);
    create_snapshot(&mut fs, "/out/basic.nvbk", BackupKind::Selective, &["/Novus/docs"]).expect("create");
    let good = fs.files.get("/out/basic.nvbk").cloned().unwrap();
    let put = |fs: &mut MemFs, name: &str, data: Vec<u8>| {
        fs.add_file(&format!("/bad/{}", name), &data);
        format!("/bad/{}", name)
    };

    let mut a = good.clone();
    a[0] ^= 1;
    let p = put(&mut fs, "magic", a);
    h.err("corrupt.badmagic", verify_backup(&mut fs, &p), BackupError::BadMagic);

    let mut a = good.clone();
    a[8] = 2;
    let p = put(&mut fs, "version", a);
    h.err("corrupt.version", verify_backup(&mut fs, &p), BackupError::Unsupported);

    let mut a = good.clone();
    a[12] ^= 1;
    let p = put(&mut fs, "hdrlen", a);
    h.err("corrupt.header_len", verify_backup(&mut fs, &p), BackupError::BadFormat);

    let mut a = good.clone();
    a[32] = 9;
    let p = put(&mut fs, "tag", a);
    h.err("corrupt.tag", verify_backup(&mut fs, &p), BackupError::BadFormat);

    let mut a = good.clone();
    let n = a.len();
    a[n - FOOTER_OFF] = b'X';
    let p = put(&mut fs, "footer_magic", a);
    h.err("corrupt.footer_magic", verify_backup(&mut fs, &p), BackupError::BadFormat);

    let mut a = good.clone();
    let n = a.len();
    put_u64_le(&mut a[n - FOOTER_OFF + 8..], 999);
    let p = put(&mut fs, "counts", a);
    h.err("corrupt.footer_counts", verify_backup(&mut fs, &p), BackupError::BadFormat);

    let mut a = good.clone();
    let n = a.len();
    a[n - 1] ^= 1;
    let p = put(&mut fs, "digest", a);
    h.err("corrupt.footer_digest", verify_backup(&mut fs, &p), BackupError::HashMismatch);

    let mut a = good.clone();
    let idx = find_subslice(&a, b"hello world").expect("payload present");
    a[idx + 3] ^= 1;
    let p = put(&mut fs, "payload", a);
    h.err("corrupt.file_payload", verify_backup(&mut fs, &p), BackupError::HashMismatch);
    h.err("corrupt.list_payload", list_backup(&mut fs, &p, &mut |_, _, _, _| {}), BackupError::HashMismatch);

    let mut a = good.clone();
    let n = a.len();
    a.truncate(n - 10);
    let p = put(&mut fs, "trunc", a);
    h.err("corrupt.truncated_footer", verify_backup(&mut fs, &p), BackupError::Truncated);

    let mut a = good.clone();
    a.truncate(20);
    let p = put(&mut fs, "trunc2", a);
    h.err("corrupt.truncated_header", verify_backup(&mut fs, &p), BackupError::Truncated);

    let mut a = good.clone();
    a.push(0x55);
    let p = put(&mut fs, "trailing", a);
    h.err("corrupt.trailing", verify_backup(&mut fs, &p), BackupError::BadFormat);

    /* Archive path traversal and absolute paths are rejected even when the
     * surrounding record structure hashes correctly. */
    let mut fs2 = MemFs::new();
    fs2.add_file("/ab", b"x");
    fs2.add_file("/abc", b"y");
    create_snapshot(&mut fs2, "/out/ab.nvbk", BackupKind::Selective, &["/ab"]).expect("ab");
    create_snapshot(&mut fs2, "/out/abc.nvbk", BackupKind::Selective, &["/abc"]).expect("abc");
    let mut ab = fs2.files.get("/out/ab.nvbk").cloned().unwrap();
    let pos = find_subslice(&ab, b"ab").expect("path ab");
    ab[pos] = b'.';
    ab[pos + 1] = b'.';
    fs2.add_file("/bad/dotdot.nvbk", &ab);
    h.err("corrupt.path_dotdot", verify_backup(&mut fs2, "/bad/dotdot.nvbk"), BackupError::InvalidPath);
    let mut abc = fs2.files.get("/out/abc.nvbk").cloned().unwrap();
    let pos = find_subslice(&abc, b"abc").expect("path abc");
    abc[pos] = b'/';
    fs2.add_file("/bad/abs.nvbk", &abc);
    h.err("corrupt.path_absolute", verify_backup(&mut fs2, "/bad/abs.nvbk"), BackupError::InvalidPath);

    /* Header magic needs a full 32-byte header to be read first. */
    fs.add_file("/bad/short.bin", b"junk");
    h.err("corrupt.truncated_short", verify_backup(&mut fs, "/bad/short.bin"), BackupError::Truncated);
    h.err("corrupt.missing", verify_backup(&mut fs, "/bad/nothere.nvbk"), BackupError::NotFound);
}

const FOOTER_OFF: usize = 72;

fn put_u64_le(dst: &mut [u8], v: u64) {
    dst[..8].copy_from_slice(&v.to_le_bytes());
}

fn test_failure_cleanup_and_restore_safety(h: &mut H) {
    let mut fs = MemFs::new();
    setup_basic(&mut fs);
    create_snapshot(&mut fs, "/out/basic.nvbk", BackupKind::Selective, &["/Novus/docs"]).expect("create");

    /* A corrupt archive must not touch existing restored files. */
    let mut bad = fs.files.get("/out/basic.nvbk").cloned().unwrap();
    let idx = find_subslice(&bad, b"hello world").unwrap();
    bad[idx + 3] ^= 1;
    fs.add_file("/badcopy.nvbk", &bad);
    fs.add_file("/safe/Novus/docs/hello.txt", b"safe-old");
    h.err("safety.corrupt_restore", restore_backup(&mut fs, "/badcopy.nvbk", "/safe", None), BackupError::HashMismatch);
    h.eq("safety.corrupt_target_kept", fs.files.get("/safe/Novus/docs/hello.txt").cloned().unwrap(), b"safe-old".to_vec());
    h.check("safety.corrupt_no_temp", !fs.files.contains_key("/safe/Novus/docs/hello.txt.nvbk-tmp"), "temp remains");

    /* Write failure while restoring discards the staging file and keeps the
     * previous target content. */
    fs.add_file("/wfail/Novus/docs/hello.txt", b"keep-me");
    fs.write_budget = Some(0);
    h.err("safety.write_fail", restore_backup(&mut fs, "/out/basic.nvbk", "/wfail", None), BackupError::Io);
    fs.write_budget = None;
    h.eq("safety.write_fail_target_kept", fs.files.get("/wfail/Novus/docs/hello.txt").cloned().unwrap(), b"keep-me".to_vec());
    for p in fs.files.keys() {
        if p.starts_with("/wfail/") && p.ends_with(".nvbk-tmp") {
            h.check("safety.write_fail_no_temp", false, &format!("left {}", p));
        }
    }

    /* Rename failure also cleans the temp file and keeps the target. */
    fs.add_file("/rfail/Novus/docs/hello.txt", b"still-here");
    fs.deny_rename_to = Some("/rfail/Novus/docs/hello.txt".to_string());
    h.err("safety.rename_fail", restore_backup(&mut fs, "/out/basic.nvbk", "/rfail", None), BackupError::Io);
    fs.deny_rename_to = None;
    h.eq("safety.rename_fail_target_kept", fs.files.get("/rfail/Novus/docs/hello.txt").cloned().unwrap(), b"still-here".to_vec());
    h.check("safety.rename_fail_no_temp", !fs.files.contains_key("/rfail/Novus/docs/hello.txt.nvbk-tmp"), "temp remains");

    /* Destination write failure during create removes the partial archive. */
    fs.write_budget = Some(40);
    h.err("safety.create_write_fail", create_snapshot(&mut fs, "/out/partial.nvbk", BackupKind::Selective, &["/Novus/docs"]), BackupError::Io);
    fs.write_budget = None;
    h.check("safety.create_no_partial", !fs.files.contains_key("/out/partial.nvbk"), "partial archive left");

    /* A file changing between the hash pass and copy pass aborts create. */
    let mut fs2 = MemFs::new();
    fs2.add_file("/chg/keep.txt", b"stable");
    fs2.add_file("/chg/big.bin", b"original-original");
    fs2.change_on_open = Some(("/chg/big.bin".to_string(), b"changed".to_vec()));
    h.err("safety.source_changed", create_snapshot(&mut fs2, "/out/chg.nvbk", BackupKind::Selective, &["/chg"]), BackupError::Changed);
    h.check("safety.source_changed_cleanup", !fs2.files.contains_key("/out/chg.nvbk"), "partial archive left");

    /* Restore read-only filesystem / write denial: target untouched. */
    fs.deny_write_prefix = Some("/ro/".to_string());
    fs.add_file("/ro/Novus/docs/hello.txt", b"readonly-old");
    h.err("safety.restore_denied", restore_backup(&mut fs, "/out/basic.nvbk", "/ro", None), BackupError::Io);
    fs.deny_write_prefix = None;
    h.eq("safety.restore_denied_kept", fs.files.get("/ro/Novus/docs/hello.txt").cloned().unwrap(), b"readonly-old".to_vec());
}

fn test_input_validation(h: &mut H) {
    let mut fs = MemFs::new();
    setup_basic(&mut fs);
    h.err("valid.dest_root", create_snapshot(&mut fs, "/", BackupKind::Full, &[]), BackupError::InvalidPath);
    h.err("valid.no_sources", create_snapshot(&mut fs, "/o/x.nvbk", BackupKind::Selective, &[]), BackupError::InvalidPath);
    h.err("valid.relative_src", create_snapshot(&mut fs, "/o/x.nvbk", BackupKind::Selective, &["Novus/docs"]), BackupError::InvalidPath);
    h.err("valid.missing_src", create_snapshot(&mut fs, "/o/x.nvbk", BackupKind::Selective, &["/no/such"]), BackupError::NotFound);
    h.err("valid.dest_is_source", create_snapshot(&mut fs, "/Novus/docs/hello.txt", BackupKind::Selective, &["/Novus/docs/hello.txt"]), BackupError::InvalidPath);
    h.err("valid.rel_root", restore_backup(&mut fs, "/missing.nvbk", "relative", None), BackupError::InvalidPath);
    h.check("valid.no_archive_created", !fs.files.contains_key("/o/x.nvbk"), "created on invalid input");
}

fn main() {
    let mut h = H::new();
    test_basic_roundtrip(&mut h);
    test_prefix_boundary_and_single_file(&mut h);
    test_full_snapshot_exclusions(&mut h);
    test_corruption(&mut h);
    test_failure_cleanup_and_restore_safety(&mut h);
    test_input_validation(&mut h);
    println!("[BACKUP-TEST] {} checks, {} failures", h.checks, h.fails);
    if h.fails != 0 {
        std::process::exit(1);
    }
}
