//! `unzip` / `unrar` / `7z` / `tar` / `extract` archive commands (nsh).
//!
//! The heavy lifting lives in `crate::archive`; this module only opens the
//! source file through the VFS, parses familiar command-line syntax, prints
//! listings and materialises entries through an `ExtractSink` backed by
//! `fs::openat`/`from_mkdir`/`write_all`.

use super::{Cmd, Sink, Shell, Stdin};
use crate::archive::{self, ArchiveError, ListSink, ExtractSink, Source};
use crate::fs;
use core::cmp::min;

const PATH_MAX: usize = 256;
const ARCHIVE_DICT_SIZE: usize = 16 * 1024 * 1024;
static mut ARCHIVE_DICT: [u8; ARCHIVE_DICT_SIZE] = [0; ARCHIVE_DICT_SIZE];

fn dict_buf() -> &'static mut [u8] {
    unsafe { &mut *core::ptr::addr_of_mut!(ARCHIVE_DICT) }
}

fn puts(out: &mut dyn Sink, s: &str) {
    out.write(s.as_bytes());
}

fn put_u64(out: &mut dyn Sink, v: u64, width: usize) {
    let mut b = [0u8; 20];
    let n = archive::fmt_u64(v, &mut b);
    let mut pad = width.saturating_sub(n);
    while pad > 0 {
        out.write(b" ");
        pad -= 1;
    }
    out.write(&b[..n]);
}

fn err_text(e: ArchiveError) -> &'static str {
    match e {
        ArchiveError::BadFormat => "not a recognised archive format",
        ArchiveError::Truncated => "unexpected end of archive",
        ArchiveError::BadData => "corrupt archive data or CRC mismatch",
        ArchiveError::Unsupported => "unsupported codec or filter in archive",
        ArchiveError::Encrypted => "archive is encrypted",
        ArchiveError::Io => "I/O error",
        ArchiveError::TooLarge => "entry does not match its declared size",
        ArchiveError::NoSpace => "dictionary buffer too small",
    }
}

struct FdSource {
    fd: u64,
    len: u64,
}

impl FdSource {
    fn new(fd: u64, len: u64) -> FdSource { FdSource { fd, len } }
}

impl Source for FdSource {
    fn len(&self) -> u64 { self.len }
    fn read_at(&self, off: u64, buf: &mut [u8]) -> usize {
        let mut done = 0usize;
        while done < buf.len() {
            let want = min(buf.len() - done, fs::IO_MAX);
            let n = fs::pread(
                self.fd,
                &mut buf[done..done + want],
                off.saturating_add(done as u64) as i64,
            );
            if n <= 0 { break; }
            done += n as usize;
        }
        done
    }
}

struct ListPrinter<'a> {
    out: &'a mut dyn Sink,
    count: u64,
    total: u64,
}

impl<'a> ListSink for ListPrinter<'a> {
    fn entry(&mut self, path: &[u8], size: u64, packed: u64, is_dir: bool) {
        self.count += 1;
        self.total += size;
        self.out.write(b"  ");
        self.out.write(if is_dir { b"d" } else { b"-" });
        self.out.write(b" ");
        put_u64(self.out, size, 10);
        self.out.write(b" ");
        put_u64(self.out, packed, 10);
        self.out.write(b"  ");
        self.out.write(path);
        self.out.write(b"\n");
    }
    fn note(&mut self, msg: &str) {
        puts(self.out, "  [");
        puts(self.out, msg);
        puts(self.out, "]\n");
    }
}

struct FsSink<'o> {
    root: [u8; PATH_MAX],
    root_len: usize,
    full: [u8; PATH_MAX],
    fd: Option<u64>,
    out: &'o mut dyn Sink,
    files: u64,
    dirs: u64,
    bytes: u64,
    failed: u64,
    quiet: bool,
    verbose: bool,
}

impl<'o> FsSink<'o> {
    fn new(out: &'o mut dyn Sink, root: &[u8], quiet: bool, verbose: bool) -> FsSink<'o> {
        let mut s = FsSink {
            root: [0; PATH_MAX], root_len: 0, full: [0; PATH_MAX], fd: None,
            out, files: 0, dirs: 0, bytes: 0, failed: 0, quiet, verbose,
        };
        let mut n = root.len().min(PATH_MAX - 1);
        while n > 1 && root[n - 1] == b'/' { n -= 1; }
        s.root[..n].copy_from_slice(&root[..n]);
        s.root_len = n;
        s
    }

    fn build_full(&mut self, rel: &[u8]) -> Option<usize> {
        let mut n = 0usize;
        for i in 0..self.root_len {
            if n >= PATH_MAX - 2 { return None; }
            self.full[n] = self.root[i];
            n += 1;
        }
        if n == 0 || self.full[n - 1] != b'/' {
            if n >= PATH_MAX - 2 { return None; }
            self.full[n] = b'/';
            n += 1;
        }
        let mut r = 0usize;
        while r < rel.len() && rel[r] == b'/' { r += 1; }
        let mut e = rel.len();
        while e > r && rel[e - 1] == b'/' { e -= 1; }
        if n + (e - r) >= PATH_MAX { return None; }
        self.full[n..n + (e - r)].copy_from_slice(&rel[r..e]);
        n += e - r;
        Some(n)
    }

    fn mkdir_path(&self, bytes: &[u8]) {
        let Ok(s) = core::str::from_utf8(bytes) else { return; };
        if s.is_empty() || s == "/" { return; }
        let _ = fs::mkdir(s);
    }

    fn ensure_parents(&self, full: &[u8]) {
        let mut i = 0usize;
        while i < full.len() {
            if full[i] == b'/' && i > 0 {
                let prefix = &full[..i];
                self.mkdir_path(prefix);
            }
            i += 1;
        }
    }

    fn finish(&mut self, res: Result<(), ArchiveError>) -> i32 {
        if let Some(fd) = self.fd.take() { fs::close(fd); }
        if let Err(e) = res {
            puts(self.out, "error: ");
            puts(self.out, err_text(e));
            puts(self.out, "\n");
        }
        if !self.quiet || res.is_err() || self.failed > 0 {
            puts(self.out, "extracted ");
            put_u64(self.out, self.files, 1);
            puts(self.out, " files, ");
            put_u64(self.out, self.dirs, 1);
            puts(self.out, " directories, ");
            put_u64(self.out, self.bytes, 1);
            puts(self.out, " bytes");
            if self.failed > 0 {
                puts(self.out, " (");
                put_u64(self.out, self.failed, 1);
                puts(self.out, " failed)");
            }
            puts(self.out, "\n");
        }
        if res.is_err() || self.failed > 0 { 1 } else { 0 }
    }
}

impl<'o> ExtractSink for FsSink<'o> {
    fn begin(&mut self, path: &[u8], _size: u64, is_dir: bool) -> Result<bool, ArchiveError> {
        let Some(flen) = self.build_full(path) else {
            puts(self.out, "archive: path too long: ");
            self.out.write(path);
            puts(self.out, "\n");
            self.failed += 1;
            return Ok(false);
        };
        if is_dir {
            self.ensure_parents(&self.full[..flen]);
            self.mkdir_path(&self.full[..flen]);
            self.dirs += 1;
            if self.verbose && !self.quiet {
                puts(self.out, "  mkdir ");
                self.out.write(&self.full[..flen]);
                puts(self.out, "\n");
            }
            return Ok(false);
        }
        self.ensure_parents(&self.full[..flen]);
        let open_res: Result<u64, &'static str> = {
            let Ok(ps) = core::str::from_utf8(&self.full[..flen]) else {
                puts(self.out, "archive: skipped non-UTF-8 path\n");
                self.failed += 1;
                return Ok(false);
            };
            match fs::openat(fs::AT_FDCWD, ps, fs::O_WRONLY | fs::O_CREAT | fs::O_TRUNC) {
                Ok(fd) => Ok(fd),
                Err(_) => Err("open"),
            }
        };
        match open_res {
            Ok(fd) => {
                self.fd = Some(fd);
                if self.verbose && !self.quiet {
                    puts(self.out, "  ");
                    self.out.write(&self.full[..flen]);
                    puts(self.out, "\n");
                }
                Ok(true)
            }
            Err(_) => {
                puts(self.out, "archive: cannot create ");
                self.out.write(&self.full[..flen]);
                puts(self.out, "\n");
                self.failed += 1;
                Ok(false)
            }
        }
    }

    fn data(&mut self, data: &[u8]) -> Result<(), ArchiveError> {
        if let Some(fd) = self.fd {
            if fs::write_all_result(fd, data).is_err() {
                return Err(ArchiveError::Io);
            }
            self.bytes += data.len() as u64;
        }
        Ok(())
    }

    fn end(&mut self, ok: bool) {
        if let Some(fd) = self.fd.take() { fs::close(fd); }
        if ok {
            self.files += 1;
        } else {
            self.failed += 1;
        }
    }

    fn note(&mut self, msg: &str) {
        if !self.quiet {
            puts(self.out, "  [");
            puts(self.out, msg);
            puts(self.out, "]\n");
        }
    }
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum Style {
    Unzip,
    SevenZ,
    Tar,
}

fn cmd_help(out: &mut dyn Sink, style: Style) {
    match style {
        Style::Unzip => puts(out,
            "Usage: unzip [-l] [-d DIR] ARCHIVE.zip\n\
             List or extract a ZIP archive into DIR (default: current directory).\n\
               -l, --list         list entries only\n\
               -d, --directory=DIR  extract into DIR (created if needed)\n\
               -q, --quiet        suppress progress/summary\n\
               -o                 overwrite files (always on)\n\
               -v, --verbose      print every extracted path\n\
             Aliases: unrar, un7z, untar behave the same for RAR/7z/tar)\n"),
        Style::SevenZ => puts(out,
            "Usage: 7z l ARCHIVE\n      7z x [-oDIR] ARCHIVE\n\
             List or extract 7z, ZIP, RAR, tar/tar.gz archives.\n\
               l, list           list archive entries\n\
               x, e, extract     extract entries (default action)\n\
               -oDIR             extract into DIR (also -o DIR / -d DIR)\n\
               -y                assume yes (no-op)\n\
             Aliases: un7z ARCHIVE [-d DIR]\n"),
        Style::Tar => puts(out,
            "Usage: tar -t [-f] ARCHIVE[.tar|.tar.gz|.tgz]\n\
             tar -x [-f] ARCHIVE [-C DIR]\n\
             tar -tzf ARCHIVE\n\
             List or extract tar and gzip-compressed tar archives.\n\
               -t, --list        list entries\n\
               -x, --extract     extract entries (default if no mode given)\n\
               -f FILE           archive file (may be attached: -xf ARCHIVE)\n\
               -C DIR            extract into DIR (also --directory=DIR)\n\
               -z, -j            accepted (gzip/auto detected)\n\
               -v, -q            verbose / quiet\n\
             Alias: untar ARCHIVE [-l] [-d DIR]\n"),
    }
}

fn open_source(path: &str, out: &mut dyn Sink) -> Option<(FdSource, u64)> {
    let st = fs::stat(path);
    let Some(st) = st else {
        puts(out, "archive: cannot stat '");
        puts(out, path);
        puts(out, "'\n");
        return None;
    };
    if st.mode == fs::MODE_DIR {
        puts(out, "archive: '");
        puts(out, path);
        puts(out, "' is a directory\n");
        return None;
    }
    match fs::openat(fs::AT_FDCWD, path, fs::O_RDONLY) {
        Ok(fd) => Some((FdSource::new(fd, st.size), fd)),
        Err(_) => {
            puts(out, "archive: cannot open '");
            puts(out, path);
            puts(out, "'\n");
            None
        }
    }
}

fn run_archive(
    shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink, style: Style,
) -> i32 {
    let mut list_only = false;
    let mut quiet = false;
    let mut verbose = false;
    let mut dest: Option<&[u8]> = None;
    let mut file_arg: Option<&[u8]> = None;
    let mut action_seen = false;
    let mut positional = 0usize;
    let mut i = 1usize;
    let mut end_opts = false;
    while i < cmd.argc {
        let a = cmd.argv[i];
        if !end_opts && a == b"--" {
            end_opts = true;
            i += 1;
            continue;
        }
        if !end_opts && a.len() > 2 && &a[..2] == b"--" {
            let body = &a[2..];
            let (key, val) = match body.iter().position(|&c| c == b'=') {
                Some(p) => (&body[..p], Some(&body[p + 1..])),
                None => (body, None),
            };
            match key {
                b"list" => list_only = true,
                b"extract" => list_only = false,
                b"quiet" | b"silent" => quiet = true,
                b"verbose" => verbose = true,
                b"help" => { cmd_help(out, style); return 0; }
                b"file" => {
                    if let Some(v) = val { file_arg = Some(v); }
                    else if i + 1 < cmd.argc { i += 1; file_arg = Some(cmd.argv[i]); }
                    else { puts(out, "archive: --file requires an argument\n"); return 2; }
                }
                b"directory" => {
                    if let Some(v) = val { dest = Some(v); }
                    else if i + 1 < cmd.argc { i += 1; dest = Some(cmd.argv[i]); }
                    else { puts(out, "archive: --directory requires an argument\n"); return 2; }
                }
                _ => {
                    puts(out, "archive: unknown option '");
                    out.write(a);
                    puts(out, "'\n");
                    return 2;
                }
            }
            i += 1;
            continue;
        }
        if !end_opts && a.len() >= 2 && a[0] == b'-' && a != b"-" {
            let mut j = 1usize;
            while j < a.len() {
                let c = a[j];
                match style {
                    Style::Unzip => match c {
                        b'l' => list_only = true,
                        b'q' => quiet = true,
                        b'o' | b'y' => {}
                        b'v' => verbose = true,
                        b'h' => { cmd_help(out, style); return 0; }
                        b'd' => {
                            if j + 1 < a.len() {
                                dest = Some(&a[j + 1..]);
                                break;
                            } else if i + 1 < cmd.argc {
                                i += 1;
                                dest = Some(cmd.argv[i]);
                            } else {
                                puts(out, "archive: -d requires a directory\n");
                                return 2;
                            }
                        }
                        _ => {
                            puts(out, "archive: unknown option '-");
                            putc(out, c);
                            puts(out, "'\n");
                            return 2;
                        }
                    },
                    Style::SevenZ => match c {
                        b'l' => list_only = true,
                        b'y' => {}
                        b'q' => quiet = true,
                        b'v' => verbose = true,
                        b'h' => { cmd_help(out, style); return 0; }
                        b'o' | b'd' => {
                            if j + 1 < a.len() {
                                dest = Some(&a[j + 1..]);
                                break;
                            } else if i + 1 < cmd.argc {
                                i += 1;
                                dest = Some(cmd.argv[i]);
                            } else {
                                puts(out, "archive: -o requires a directory\n");
                                return 2;
                            }
                        }
                        _ => {
                            puts(out, "archive: unknown option '-");
                            putc(out, c);
                            puts(out, "'\n");
                            return 2;
                        }
                    },
                    Style::Tar => match c {
                        b'x' => list_only = false,
                        b't' | b'l' => list_only = true,
                        b'z' | b'j' | b'p' => {}
                        b'q' => quiet = true,
                        b'v' => verbose = true,
                        b'h' => { cmd_help(out, style); return 0; }
                        b'f' => {
                            if j + 1 < a.len() {
                                file_arg = Some(&a[j + 1..]);
                                break;
                            } else if i + 1 < cmd.argc {
                                i += 1;
                                file_arg = Some(cmd.argv[i]);
                            } else {
                                puts(out, "tar: -f requires a file\n");
                                return 2;
                            }
                        }
                        b'C' => {
                            if j + 1 < a.len() {
                                dest = Some(&a[j + 1..]);
                                break;
                            } else if i + 1 < cmd.argc {
                                i += 1;
                                dest = Some(cmd.argv[i]);
                            } else {
                                puts(out, "tar: -C requires a directory\n");
                                return 2;
                            }
                        }
                        _ => {
                            puts(out, "tar: unknown option '-");
                            putc(out, c);
                            puts(out, "'\n");
                            return 2;
                        }
                    },
                }
                j += 1;
            }
            i += 1;
            continue;
        }
        // Positional argument.
        if style == Style::SevenZ && !action_seen && positional == 0 {
            action_seen = true;
            match a {
                b"l" | b"list" | b"L" => { list_only = true; i += 1; continue; }
                b"x" | b"e" | b"extract" => { list_only = false; i += 1; continue; }
                b"t" | b"test" => { list_only = true; i += 1; continue; }
                b"h" | b"help" | b"-h" => { cmd_help(out, style); return 0; }
                _ => {}
            }
            positional += 1;
            if file_arg.is_none() { file_arg = Some(a); }
            else { puts(out, "7z: too many arguments\n"); return 2; }
            i += 1;
            continue;
        }
        if style == Style::Tar && !action_seen && positional == 0 && a.len() >= 2
            && (a[0] == b'x' || a[0] == b't' || a[0] == b'l')
            && a.iter().all(|&c| b"xtljzpfvC".contains(&c))
        {
            // Old-style bundle without leading dash: `tar xzf archive`.
            action_seen = true;
            let mut j = 0usize;
            while j < a.len() {
                let c = a[j];
                match c {
                    b'x' => list_only = false,
                    b't' | b'l' => list_only = true,
                    b'z' | b'j' | b'p' => {}
                    b'v' => verbose = true,
                    b'f' | b'C' => {
                        if j + 1 < a.len() {
                            if c == b'f' { file_arg = Some(&a[j + 1..]); }
                            else { dest = Some(&a[j + 1..]); }
                            break;
                        } else if i + 1 < cmd.argc {
                            i += 1;
                            if c == b'f' { file_arg = Some(cmd.argv[i]); }
                            else { dest = Some(cmd.argv[i]); }
                        } else {
                            puts(out, "tar: missing option argument\n");
                            return 2;
                        }
                    }
                    _ => {}
                }
                j += 1;
            }
            i += 1;
            continue;
        }
        positional += 1;
        if file_arg.is_none() {
            file_arg = Some(a);
        } else {
            puts(out, "archive: too many arguments\n");
            return 2;
        }
        i += 1;
    }
    let Some(file_arg) = file_arg else {
        cmd_help(out, style);
        return 2;
    };
    let Ok(file) = core::str::from_utf8(file_arg) else {
        puts(out, "archive: invalid UTF-8 in archive path\n");
        return 2;
    };
    let Some((src, src_fd)) = open_source(file, out) else { return 1; };
    let Some(kind) = archive::detect(&src, Some(file)) else {
        fs::close(src_fd);
        puts(out, "archive: unrecognised or unsupported archive format: ");
        puts(out, file);
        puts(out, "\n");
        return 1;
    };
    if list_only {
        let mut lp = ListPrinter { out, count: 0, total: 0 };
        let res = archive::list(&src, kind, &mut lp);
        fs::close(src_fd);
        if let Err(e) = res {
            puts(lp.out, "archive: ");
            puts(lp.out, err_text(e));
            puts(lp.out, "\n");
            return 1;
        }
        puts(lp.out, "  ");
        put_u64(lp.out, lp.count, 1);
        puts(lp.out, " entries, ");
        put_u64(lp.out, lp.total, 1);
        puts(lp.out, " bytes uncompressed\n");
        return 0;
    }
    let mut dest_buf = [0u8; PATH_MAX];
    let root: &[u8] = if let Some(d) = dest {
        let n = shell.abs_path(d, &mut dest_buf);
        if n == 0 {
            fs::close(src_fd);
            puts(out, "archive: invalid destination\n");
            return 2;
        }
        &dest_buf[..n]
    } else {
        &shell.cwd[..shell.cwd_len]
    };
    // Make sure the destination root exists.
    if let Ok(rs) = core::str::from_utf8(root) {
        if rs != "/" { let _ = fs::mkdir(rs); }
    }
    let mut sink = FsSink::new(out, root, quiet, verbose);
    let res = archive::extract(&src, kind, dict_buf(), &mut sink);
    fs::close(src_fd);
    let code = sink.finish(res);
    code
}

fn putc(out: &mut dyn Sink, c: u8) { out.write(&[c]); }

pub fn cmd_unzip(shell: &mut Shell, cmd: &Cmd, stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    run_archive(shell, cmd, stdin, out, Style::Unzip)
}
pub fn cmd_unrar(shell: &mut Shell, cmd: &Cmd, stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    run_archive(shell, cmd, stdin, out, Style::Unzip)
}
pub fn cmd_un7z(shell: &mut Shell, cmd: &Cmd, stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    run_archive(shell, cmd, stdin, out, Style::Unzip)
}
pub fn cmd_untar(shell: &mut Shell, cmd: &Cmd, stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    run_archive(shell, cmd, stdin, out, Style::Unzip)
}
pub fn cmd_extract(shell: &mut Shell, cmd: &Cmd, stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    run_archive(shell, cmd, stdin, out, Style::Unzip)
}
pub fn cmd_7z(shell: &mut Shell, cmd: &Cmd, stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    run_archive(shell, cmd, stdin, out, Style::SevenZ)
}
pub fn cmd_tar(shell: &mut Shell, cmd: &Cmd, stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    run_archive(shell, cmd, stdin, out, Style::Tar)
}
