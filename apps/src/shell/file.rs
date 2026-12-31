//! `file`: determine the type of files from their contents.
//!
//! Matches the commonly used GNU `file` 5.41 subset with an allocator-free
//! recognizer built on the first 4 KiB of each input: ASCII/UTF-8 text (with
//! line-terminator annotations), empty files, directories, PNG, GIF, JPEG
//! (JFIF), PDF, gzip, bzip2, xz, ZIP, POSIX tar and ELF headers (including
//! program/section header inspection for linked and stripped state).
//! Options: `-b`, `-i`, `--mime-type`, `--mime-encoding`, `-N`, `-0`,
//! `-F/--separator`, `-L/-h`, `--help`, `-v/--version`. Options that would
//! require libmagic's rule engine or recursive uncompression are rejected
//! explicitly instead of silently mis-handled.

use super::{to_str, Cmd, Sink, Shell, Stdin, PATH_MAX};
use crate::fs;

const FILE_SHORT_USAGE: &str = "Usage: file [-bcCdEhikLlNnprsSvzZ0] [--apple] [--extension] [--mime-encoding]
            [--mime-type] [-e <testname>] [-F <separator>]  [-f <namefile>]
            [-m <magicfiles>] [-P <parameter=value>] [--exclude-quiet]
            <file> ...
       file -C [-m <magicfiles>]
       file [--help]
";

const FILE_HELP: &str = r#"Usage: file [OPTION...] [FILE...]
Determine type of FILEs.

      --help                 display this help and exit
  -v, --version              output version information and exit
  -m, --magic-file LIST      use LIST as a colon-separated list of magic
                               number files
  -z, --uncompress           try to look inside compressed files
  -Z, --uncompress-noreport  only print the contents of compressed files
  -b, --brief                do not prepend filenames to output lines
  -c, --checking-printout    print the parsed form of the magic file, use in
                               conjunction with -m to debug a new magic file
                               before installing it
  -e, --exclude TEST         exclude TEST from the list of test to be
                               performed for file. Valid tests are:
                               apptype, ascii, cdf, compress, csv, elf,
                               encoding, soft, tar, json, text,
                               tokens
      --exclude-quiet TEST         like exclude, but ignore unknown tests
  -f, --files-from FILE      read the filenames to be examined from FILE
  -F, --separator STRING     use string as separator instead of `:'
  -i, --mime                 output MIME type strings (--mime-type and
                               --mime-encoding)
      --apple                output the Apple CREATOR/TYPE
      --extension            output a slash-separated list of extensions
      --mime-type            output the MIME type
      --mime-encoding        output the MIME encoding
  -k, --keep-going           don't stop at the first match
  -l, --list                 list magic strength
  -L, --dereference          follow symlinks (default if POSIXLY_CORRECT is set)
  -h, --no-dereference       don't follow symlinks (default if POSIXLY_CORRECT is not set) (default)
  -n, --no-buffer            do not buffer output
  -N, --no-pad               do not pad output
  -0, --print0               terminate filenames with ASCII NUL
  -p, --preserve-date        preserve access times on files
  -P, --parameter            set file engine parameter limits
                                   bytes 1048576 max bytes to look inside file
                               elf_notes     256 max ELF notes processed
                               elf_phnum    2048 max ELF prog sections processed
                               elf_shnum   32768 max ELF sections processed
                                encoding   65536 max bytes to scan for encoding
                                   indir      50 recursion limit for indirection
                                    name      50 use limit for name/use magic
                                   regex    8192 length limit for REGEX searches
  -r, --raw                  don't translate unprintable chars to \ooo
  -s, --special-files        treat special (block/char devices) files as
                             ordinary ones
  -S, --no-sandbox           disable system call sandboxing
  -C, --compile              compile file specified by -m
  -d, --debug                print debugging messages

Report bugs to https://bugs.astron.com/
"#;

const VERSION: &str = "file (Novus OS nsh) 1.0\n";
const READ_CAP: usize = 4096;
const DESC_CAP: usize = 512;

struct Info {
    desc: [u8; DESC_CAP],
    dlen: usize,
    mime: &'static str,
    enc: &'static str,
    err: bool,
}

impl Info {
    fn new() -> Info {
        Info {
            desc: [0u8; DESC_CAP],
            dlen: 0,
            mime: "application/octet-stream",
            enc: "binary",
            err: false,
        }
    }

    fn push_byte(&mut self, b: u8) {
        if self.dlen < DESC_CAP {
            self.desc[self.dlen] = b;
            self.dlen += 1;
        }
    }

    fn push_bytes(&mut self, s: &[u8]) {
        let mut i = 0usize;
        while i < s.len() {
            self.push_byte(s[i]);
            i += 1;
        }
    }

    fn push(&mut self, s: &str) {
        self.push_bytes(s.as_bytes());
    }

    fn push_u64(&mut self, mut v: u64) {
        let mut digits = [0u8; 20];
        let mut n = 0usize;
        if v == 0 {
            self.push_byte(b'0');
            return;
        }
        while v > 0 {
            digits[n] = b'0' + (v % 10) as u8;
            n += 1;
            v /= 10;
        }
        while n > 0 {
            n -= 1;
            self.push_byte(digits[n]);
        }
    }

    fn push_2digit(&mut self, v: u8) {
        if v >= 10 {
            self.push_byte(b'0' + v / 10);
        } else {
            self.push_byte(b'0');
        }
        self.push_byte(b'0' + v % 10);
    }
}

fn rd_u16le(b: &[u8], o: usize) -> u16 {
    u16::from_le_bytes([b[o], b[o + 1]])
}

fn rd_u16be(b: &[u8], o: usize) -> u16 {
    u16::from_be_bytes([b[o], b[o + 1]])
}

fn rd_u32le(b: &[u8], o: usize) -> u32 {
    u32::from_le_bytes([b[o], b[o + 1], b[o + 2], b[o + 3]])
}

fn rd_u32be(b: &[u8], o: usize) -> u32 {
    u32::from_be_bytes([b[o], b[o + 1], b[o + 2], b[o + 3]])
}

fn rd_u64(b: &[u8], o: usize, le: bool) -> u64 {
    let mut a = [0u8; 8];
    a.copy_from_slice(&b[o..o + 8]);
    if le {
        u64::from_le_bytes(a)
    } else {
        u64::from_be_bytes(a)
    }
}

fn rd_u32(b: &[u8], o: usize, le: bool) -> u32 {
    if le {
        rd_u32le(b, o)
    } else {
        rd_u32be(b, o)
    }
}

fn rd_u16(b: &[u8], o: usize, le: bool) -> u16 {
    if le {
        rd_u16le(b, o)
    } else {
        rd_u16be(b, o)
    }
}

fn ascii_allowed(b: u8) -> bool {
    b == b'\t' || b == b'\n' || b == b'\r' || b == 0x0c || b == 0x08 || b == 0x1b || (b >= 0x20 && b <= 0x7e)
}

fn scan_ascii(buf: &[u8], start: usize) -> bool {
    let mut i = start;
    while i < buf.len() {
        if !ascii_allowed(buf[i]) {
            return false;
        }
        i += 1;
    }
    true
}

fn has_nonascii(buf: &[u8]) -> bool {
    let mut i = 0usize;
    while i < buf.len() {
        if buf[i] >= 0x80 {
            return true;
        }
        i += 1;
    }
    false
}

fn utf8_text(buf: &[u8], start: usize) -> bool {
    let mut i = start;
    while i < buf.len() {
        let b = buf[i];
        if b < 0x80 {
            if !ascii_allowed(b) {
                return false;
            }
            i += 1;
            continue;
        }
        let len: usize;
        if b >= 0xc2 && b <= 0xdf {
            len = 2;
        } else if b >= 0xe0 && b <= 0xef {
            len = 3;
        } else if b >= 0xf0 && b <= 0xf4 {
            len = 4;
        } else {
            return false;
        }
        if i + len > buf.len() {
            return false;
        }
        let mut j = 1usize;
        while j < len {
            if buf[i + j] < 0x80 || buf[i + j] > 0xbf {
                return false;
            }
            j += 1;
        }
        let cp: u32 = match len {
            2 => ((b as u32 & 0x1f) << 6) | (buf[i + 1] as u32 & 0x3f),
            3 => {
                ((b as u32 & 0x0f) << 12)
                    | ((buf[i + 1] as u32 & 0x3f) << 6)
                    | (buf[i + 2] as u32 & 0x3f)
            }
            _ => {
                ((b as u32 & 0x07) << 18)
                    | ((buf[i + 1] as u32 & 0x3f) << 12)
                    | ((buf[i + 2] as u32 & 0x3f) << 6)
                    | (buf[i + 3] as u32 & 0x3f)
            }
        };
        if cp < 0x80 || (cp >= 0xd800 && cp <= 0xdfff) || cp > 0x10ffff {
            return false;
        }
        i += len;
    }
    true
}

fn append_escape_suffix(info: &mut Info, rest: &[u8]) {
    let mut i = 0usize;
    while i < rest.len() {
        if rest[i] == 0x1b {
            info.push(", with escape sequences");
            return;
        }
        i += 1;
    }
}

fn append_line_counts(info: &mut Info, crlf: u64, cr: u64, lf: u64) {
    if crlf == 0 && cr == 0 {
        if lf == 0 {
            info.push(", with no line terminators");
        }
        return;
    }
    info.push(", with ");
    let mut first = true;
    if crlf > 0 {
        info.push("CRLF");
        first = false;
    }
    if cr > 0 {
        if !first {
            info.push(", ");
        }
        info.push("CR");
        first = false;
    }
    if lf > 0 {
        if !first {
            info.push(", ");
        }
        info.push("LF");
    }
    info.push(" line terminators");
}

fn append_line_suffix(info: &mut Info, rest: &[u8]) {
    let mut i = 0usize;
    let mut crlf = 0u64;
    let mut cr = 0u64;
    let mut lf = 0u64;
    while i < rest.len() {
        if rest[i] == b'\r' {
            if i + 1 < rest.len() && rest[i + 1] == b'\n' {
                crlf += 1;
                i += 2;
            } else {
                cr += 1;
                i += 1;
            }
        } else if rest[i] == b'\n' {
            lf += 1;
            i += 1;
        } else {
            i += 1;
        }
    }
    append_line_counts(info, crlf, cr, lf);
    append_escape_suffix(info, rest);
}

fn utf16_text(buf: &[u8], info: &mut Info) -> bool {
    if buf.len() < 4 {
        return false;
    }
    let le: bool;
    if buf[0] == 0xff && buf[1] == 0xfe {
        le = true;
    } else if buf[0] == 0xfe && buf[1] == 0xff {
        le = false;
    } else {
        return false;
    }
    let mut i = 2usize;
    while i + 1 < buf.len() {
        let cu = if le {
            rd_u16le(buf, i)
        } else {
            rd_u16be(buf, i)
        };
        if cu < 0x20 && cu != 0x09 && cu != 0x0a && cu != 0x0d && cu != 0x0c && cu != 0x08 {
            return false;
        }
        if cu >= 0xd800 && cu <= 0xdfff {
            if cu <= 0xdbff && i + 3 < buf.len() {
                let lo = if le {
                    rd_u16le(buf, i + 2)
                } else {
                    rd_u16be(buf, i + 2)
                };
                if lo < 0xdc00 || lo > 0xdfff {
                    return false;
                }
                i += 2;
            } else {
                return false;
            }
        }
        i += 2;
    }
    if i != buf.len() {
        return false;
    }
    if le {
        info.push("Unicode text, UTF-16, little-endian text");
        info.enc = "utf-16le";
    } else {
        info.push("Unicode text, UTF-16, big-endian text");
        info.enc = "utf-16be";
    }
    let mut crlf = 0u64;
    let mut cr = 0u64;
    let mut lf = 0u64;
    let mut p = 2usize;
    while p + 1 < buf.len() {
        let cu = if le {
            rd_u16le(buf, p)
        } else {
            rd_u16be(buf, p)
        };
        if cu == 13 {
            let next = if p + 3 < buf.len() {
                if le { rd_u16le(buf, p + 2) } else { rd_u16be(buf, p + 2) }
            } else {
                0
            };
            if next == 10 {
                crlf += 1;
                p += 4;
                continue;
            }
            cr += 1;
        } else if cu == 10 {
            lf += 1;
        }
        p += 2;
    }
    append_line_counts(info, crlf, cr, lf);
    info.mime = "text/plain";
    true
}

fn detect_text(buf: &[u8], info: &mut Info) -> bool {
    if utf16_text(buf, info) {
        return true;
    }
    let mut start = 0usize;
    let mut bom = false;
    if buf.len() >= 3 && buf[0] == 0xef && buf[1] == 0xbb && buf[2] == 0xbf {
        start = 3;
        bom = true;
    }
    if !bom && scan_ascii(buf, start) {
        info.push("ASCII text");
        append_line_suffix(info, &buf[start..]);
        info.mime = "text/plain";
        info.enc = "us-ascii";
        return true;
    }
    if utf8_text(buf, start) {
        if bom && buf.len() > start {
            info.push("Unicode text, UTF-8 (with BOM) text");
        } else if has_nonascii(buf) {
            info.push("Unicode text, UTF-8 text");
        } else {
            info.push("ASCII text");
            info.mime = "text/plain";
            info.enc = "us-ascii";
            append_line_suffix(info, &buf[start..]);
            return true;
        }
        append_line_suffix(info, &buf[start..]);
        info.mime = "text/plain";
        info.enc = "utf-8";
        return true;
    }
    // Single-byte text: ISO-8859 when all high bytes are printable Latin-1,
    // otherwise GNU's "Non-ISO extended-ASCII text" bucket. Control bytes or
    // NUL still make the file binary.
    let mut ok = true;
    let mut noniso = false;
    let mut i = start;
    while i < buf.len() {
        let b = buf[i];
        if b < 0x80 {
            if !ascii_allowed(b) {
                ok = false;
                break;
            }
        } else if b == 0xff || (b >= 0x80 && b <= 0x9f) {
            noniso = true;
        }
        i += 1;
    }
    if ok {
        if noniso {
            info.push("Non-ISO extended-ASCII text");
            info.enc = "unknown-8bit";
        } else {
            info.push("ISO-8859 text");
            info.enc = "iso-8859-1";
        }
        append_line_suffix(info, &buf[start..]);
        info.mime = "text/plain";
        return true;
    }
    false
}

fn read_at(fd: Option<u64>, initial: &[u8], off: u64, dst: &mut [u8]) -> bool {
    if let Some(f) = fd {
        if fs::lseek(f, off as i64, fs::SEEK_SET) < 0 {
            return false;
        }
        let mut got = 0usize;
        while got < dst.len() {
            let r = fs::read(f, &mut dst[got..]);
            if r <= 0 {
                break;
            }
            got += r as usize;
        }
        return got == dst.len();
    }
    let o = off as usize;
    if o > initial.len() || dst.len() > initial.len() - o {
        return false;
    }
    dst.copy_from_slice(&initial[o..o + dst.len()]);
    true
}

fn machine_name(m: u16) -> &'static str {
    match m {
        2 => "SPARC",
        3 => "Intel 80386",
        8 => "MIPS",
        20 => "PowerPC",
        21 => "PowerPC64",
        22 => "IBM S/390",
        40 => "ARM",
        50 => "IA-64",
        62 => "x86-64",
        183 => "ARM aarch64",
        243 => "UCB RISC-V",
        _ => "unknown",
    }
}

fn buf_len_is_header(len: usize, hdr_len: usize, phnum: u32, shnum: u32) -> bool {
    len == hdr_len && phnum == 0 && shnum == 0
}

fn detect_elf(fd: Option<u64>, initial: &[u8], info: &mut Info) -> bool {
    if initial.len() < 52 {
        return false;
    }
    if initial[0] != 0x7f || initial[1] != b'E' || initial[2] != b'L' || initial[3] != b'F' {
        return false;
    }
    let class = initial[4];
    let data = initial[5];
    if (class != 1 && class != 2) || (data != 1 && data != 2) {
        return false;
    }
    let is64 = class == 2;
    let le = data == 1;
    let hdr_len = if is64 { 64usize } else { 52usize };
    if initial.len() < hdr_len {
        return false;
    }
    let etype = rd_u16(initial, 16, le);
    let machine = rd_u16(initial, 18, le);
    let ver = rd_u32(initial, 20, le);
    let osabi = initial[7];

    let phoff: u64;
    let shoff: u64;
    let phentsize: u64;
    let phnum: u32;
    let shentsize: u64;
    let shnum: u32;
    if is64 {
        phoff = rd_u64(initial, 32, le);
        shoff = rd_u64(initial, 40, le);
        phentsize = rd_u16(initial, 54, le) as u64;
        phnum = rd_u16(initial, 56, le) as u32;
        shentsize = rd_u16(initial, 58, le) as u64;
        shnum = rd_u16(initial, 60, le) as u32;
    } else {
        phoff = rd_u32(initial, 28, le) as u64;
        shoff = rd_u32(initial, 32, le) as u64;
        phentsize = rd_u16(initial, 42, le) as u64;
        phnum = rd_u16(initial, 44, le) as u32;
        shentsize = rd_u16(initial, 46, le) as u64;
        shnum = rd_u16(initial, 48, le) as u32;
    }

    let mut interp = [0u8; 128];
    let mut interp_len = 0usize;
    let mut has_dynamic = false;
    let mut dyn_off = 0u64;
    let mut dyn_sz = 0u64;
    if phnum > 0 && phentsize >= 4 && phentsize <= 128 {
        let limit = if phnum > 2048 { 2048 } else { phnum };
        let mut i = 0u32;
        let mut hdr = [0u8; 128];
        let mut four = [0u8; 4];
        while i < limit {
            let off = match phoff.checked_add((i as u64).saturating_mul(phentsize)) {
                Some(v) => v,
                None => break,
            };
            if !read_at(fd, initial, off, &mut four) {
                break;
            }
            let ptype = rd_u32(&four, 0, le);
            if ptype == 2 {
                has_dynamic = true;
                if dyn_sz == 0 {
                    let sz = phentsize as usize;
                    if read_at(fd, initial, off, &mut hdr[..sz]) {
                        let (doff, dsz) = if is64 {
                            (rd_u64(&hdr, 8, le), rd_u64(&hdr, 32, le))
                        } else {
                            (rd_u32(&hdr, 4, le) as u64, rd_u32(&hdr, 16, le) as u64)
                        };
                        dyn_off = doff;
                        dyn_sz = dsz;
                    }
                }
            }
            if ptype == 3 && interp_len == 0 {
                let sz = phentsize as usize;
                if read_at(fd, initial, off, &mut hdr[..sz]) {
                    let (poff, pfsz) = if is64 {
                        (rd_u64(&hdr, 8, le), rd_u64(&hdr, 32, le))
                    } else {
                        (rd_u32(&hdr, 4, le) as u64, rd_u32(&hdr, 16, le) as u64)
                    };
                    let want = if pfsz > 127 { 127usize } else { pfsz as usize };
                    if want > 0 {
                        let mut raw = [0u8; 127];
                        if read_at(fd, initial, poff, &mut raw[..want]) {
                            let mut n = want;
                            while n > 0 && raw[n - 1] == 0 {
                                n -= 1;
                            }
                            let mut ok = n > 0;
                            let mut q = 0usize;
                            while q < n {
                                if raw[q] < 0x20 || raw[q] > 0x7e {
                                    ok = false;
                                    break;
                                }
                                q += 1;
                            }
                            if ok {
                                interp[..n].copy_from_slice(&raw[..n]);
                                interp_len = n;
                            }
                        }
                    }
                }
            }
            i += 1;
        }
    }

    let mut is_pie = false;
    if dyn_sz >= 8 && dyn_off != 0 {
        let entsz: usize = if is64 { 16 } else { 8 };
        let mut off = dyn_off;
        let mut rem = dyn_sz;
        let mut ent = [0u8; 16];
        let mut count = 0usize;
        while rem >= entsz as u64 && count < 2048 {
            if !read_at(fd, initial, off, &mut ent[..entsz]) {
                break;
            }
            let tag = if is64 {
                rd_u64(&ent, 0, le)
            } else {
                rd_u32(&ent, 0, le) as u64
            };
            if tag == 0 {
                break;
            }
            if tag == 0x6ffffffb {
                let val = if is64 {
                    rd_u64(&ent, 8, le)
                } else {
                    rd_u32(&ent, 4, le) as u64
                };
                if val & 0x08000000 != 0 {
                    is_pie = true;
                    break;
                }
            }
            off = off.wrapping_add(entsz as u64);
            rem -= entsz as u64;
            count += 1;
        }
    }

    let mut has_symtab = false;
    if shnum > 0 && shentsize >= 8 && shentsize <= 256 {
        let limit = if shnum > 4096 { 4096 } else { shnum };
        let mut i = 0u32;
        let mut eight = [0u8; 8];
        while i < limit {
            let off = match shoff.checked_add((i as u64).saturating_mul(shentsize)) {
                Some(v) => v,
                None => break,
            };
            if !read_at(fd, initial, off, &mut eight) {
                break;
            }
            let sht = rd_u32(&eight, 4, le);
            if sht == 2 {
                has_symtab = true;
                break;
            }
            if sht == 6 {
                has_dynamic = true;
            }
            i += 1;
        }
    }
    info.push("ELF ");
    if is64 {
        info.push("64-bit");
    } else {
        info.push("32-bit");
    }
    if le {
        info.push(" LSB ");
    } else {
        info.push(" MSB ");
    }
    if etype == 3 && is_pie {
        info.push("pie executable");
    } else {
        match etype {
            0 => info.push("no file type"),
            1 => info.push("relocatable"),
            2 => info.push("executable"),
            3 => info.push("shared object"),
            4 => info.push("core file"),
            _ => info.push("unknown type"),
        }
    }
    info.push(", ");
    info.push(machine_name(machine));
    info.push(", version ");
    info.push_u64(ver as u64);
    info.push(" (");
    match osabi {
        0 => info.push("SYSV"),
        1 => info.push("HP-UX"),
        2 => info.push("NetBSD"),
        3 => info.push("GNU/Linux"),
        4 => info.push("GNU/Hurd"),
        6 => info.push("Solaris"),
        9 => info.push("FreeBSD"),
        12 => info.push("OpenBSD"),
        _ => info.push("unknown"),
    }
    info.push(")");
    let bare_header = buf_len_is_header(initial.len(), hdr_len, phnum, shnum);
    if phnum == 0 {
        if !bare_header {
            info.push(", no program header");
        }
    } else if has_dynamic {
        info.push(", dynamically linked");
        if interp_len > 0 {
            info.push(", interpreter ");
            info.push_bytes(&interp[..interp_len]);
        }
    } else {
        info.push(", statically linked");
        if interp_len > 0 {
            info.push(", interpreter ");
            info.push_bytes(&interp[..interp_len]);
        }
    }
    if shnum == 0 {
        if !bare_header {
            info.push(", no section header");
        }
    } else if has_symtab {
        info.push(", not stripped");
    } else {
        info.push(", stripped");
    }
    info.mime = match etype {
        1 => "application/x-object",
        2 => "application/x-executable",
        3 => {
            if is_pie {
                "application/x-pie-executable"
            } else {
                "application/x-sharedlib"
            }
        }
        4 => "application/x-coredump",
        _ => "application/octet-stream",
    };
    info.enc = "binary";
    true
}

fn detect_png(buf: &[u8], info: &mut Info) -> bool {
    if buf.len() < 8
        || buf[0] != 0x89
        || buf[1] != b'P'
        || buf[2] != b'N'
        || buf[3] != b'G'
        || buf[4] != 0x0d
        || buf[5] != 0x0a
        || buf[6] != 0x1a
        || buf[7] != 0x0a
    {
        return false;
    }
    info.push("PNG image data");
    if buf.len() >= 29 && &buf[12..16] == b"IHDR" {
        let w = rd_u32be(buf, 16);
        let h = rd_u32be(buf, 20);
        let depth = buf[24];
        let color = buf[25];
        let interlace = buf[28];
        info.push(", ");
        info.push_u64(w as u64);
        info.push(" x ");
        info.push_u64(h as u64);
        info.push(", ");
        info.push_u64(depth as u64);
        info.push("-bit");
        match color {
            0 => info.push(" grayscale"),
            2 => info.push("/color RGB"),
            3 => info.push(" colormap"),
            4 => info.push(" gray+alpha"),
            6 => info.push("/color RGBA"),
            _ => info.push(" unknown"),
        }
        if interlace == 0 {
            info.push(", non-interlaced");
        } else {
            info.push(", interlaced");
        }
    }
    info.mime = "image/png";
    info.enc = "binary";
    true
}

fn detect_gif(buf: &[u8], info: &mut Info) -> bool {
    if buf.len() < 10 {
        return false;
    }
    if &buf[0..6] != b"GIF87a" && &buf[0..6] != b"GIF89a" {
        return false;
    }
    let w = rd_u16le(buf, 6);
    let h = rd_u16le(buf, 8);
    info.push("GIF image data, version ");
    info.push_bytes(&buf[3..6]);
    info.push(", ");
    info.push_u64(w as u64);
    info.push(" x ");
    info.push_u64(h as u64);
    info.mime = "image/gif";
    info.enc = "binary";
    true
}

fn detect_pdf(buf: &[u8], info: &mut Info) -> bool {
    if buf.len() < 5 || &buf[0..5] != b"%PDF-" {
        return false;
    }
    info.push("PDF document");
    let mut i = 5usize;
    let start = i;
    while i < buf.len() && ((buf[i] >= b'0' && buf[i] <= b'9') || buf[i] == b'.') {
        i += 1;
    }
    if i > start {
        info.push(", version ");
        info.push_bytes(&buf[start..i]);
    }
    info.mime = "application/pdf";
    info.enc = if scan_ascii(buf, 0) { "us-ascii" } else { "binary" };
    true
}

fn detect_bzip2(buf: &[u8], info: &mut Info) -> bool {
    if buf.len() < 4 || &buf[0..3] != b"BZh" {
        return false;
    }
    info.push("bzip2 compressed data");
    if buf[3] >= b'1' && buf[3] <= b'9' {
        info.push(", block size = ");
        info.push_u64(((buf[3] - b'0') as u64) * 100);
        info.push("k");
    }
    info.mime = "application/x-bzip2";
    info.enc = "binary";
    true
}

fn detect_xz(buf: &[u8], info: &mut Info) -> bool {
    if buf.len() < 8
        || buf[0] != 0xfd
        || buf[1] != b'7'
        || buf[2] != b'z'
        || buf[3] != b'X'
        || buf[4] != b'Z'
        || buf[5] != 0
    {
        return false;
    }
    info.push("XZ compressed data");
    match buf[7] {
        0 => info.push(", checksum NONE"),
        1 => info.push(", checksum CRC32"),
        4 => info.push(", checksum CRC64"),
        10 => info.push(", checksum SHA-256"),
        _ => {}
    }
    info.mime = "application/x-xz";
    info.enc = "binary";
    true
}

fn detect_gzip(buf: &[u8], info: &mut Info) -> bool {
    if buf.len() < 3 || buf[0] != 0x1f || buf[1] != 0x8b || buf[2] != 0x08 {
        return false;
    }
    info.push("gzip compressed data");
    if buf.len() >= 10 && buf[9] == 3 {
        info.push(", from Unix");
    }
    info.mime = "application/gzip";
    info.enc = "binary";
    true
}

fn detect_jpeg(buf: &[u8], info: &mut Info) -> bool {
    if buf.len() < 3 || buf[0] != 0xff || buf[1] != 0xd8 || buf[2] != 0xff {
        return false;
    }
    info.push("JPEG image data");
    if buf.len() >= 18 && buf[3] == 0xe0 && &buf[6..11] == b"JFIF\0" {
        let seg = rd_u16be(buf, 4);
        info.push(", JFIF standard ");
        info.push_u64(buf[11] as u64);
        info.push(".");
        info.push_2digit(buf[12]);
        info.push(", ");
        match buf[13] {
            0 => info.push("aspect ratio"),
            1 => info.push("resolution (DPI)"),
            2 => info.push("resolution (DPM)"),
            _ => info.push("unknown units"),
        }
        info.push(", density ");
        info.push_u64(rd_u16be(buf, 14) as u64);
        info.push("x");
        info.push_u64(rd_u16be(buf, 16) as u64);
        info.push(", segment length ");
        info.push_u64(seg as u64);
    }
    info.mime = "image/jpeg";
    info.enc = "binary";
    true
}

fn detect_zip(buf: &[u8], info: &mut Info) -> bool {
    if buf.len() < 4 {
        return false;
    }
    if &buf[0..4] == b"PK\x05\x06" {
        info.push("Zip archive data (empty)");
        info.mime = "application/zip";
        info.enc = "binary";
        return true;
    }
    if &buf[0..4] != b"PK\x03\x04" {
        return false;
    }
    let mut has_index = false;
    let mut zi = 0usize;
    while zi + 4 <= buf.len() {
        if &buf[zi..zi + 4] == b"PK\x01\x02" || &buf[zi..zi + 4] == b"PK\x05\x06" {
            has_index = true;
            break;
        }
        zi += 1;
    }
    if !has_index {
        return false;
    }
    info.push("Zip archive data");
    if buf.len() >= 10 {
        let ver = rd_u16le(buf, 4);
        let flags = rd_u16le(buf, 6);
        let method = rd_u16le(buf, 8);
        info.push(", at least v");
        info.push_u64((ver / 10) as u64);
        info.push(".");
        info.push_u64((ver % 10) as u64);
        info.push(" to extract, compression method=");
        match method {
            0 => info.push("store"),
            1 => info.push("shrink"),
            6 => info.push("implode"),
            8 => info.push("deflate"),
            9 => info.push("deflate64"),
            12 => info.push("bzip2"),
            14 => info.push("lzma"),
            93 => info.push("zstd"),
            95 => info.push("xz"),
            98 => info.push("ppmd"),
            _ => info.push("unknown"),
        }
        if flags & 1 != 0 {
            info.push(", encrypted");
        }
    }
    info.mime = "application/zip";
    info.enc = "binary";
    true
}

fn detect_tar(buf: &[u8], info: &mut Info) -> bool {
    if buf.len() < 512 || &buf[257..262] != b"ustar" {
        return false;
    }
    let mut stored = 0u64;
    let mut any = false;
    let mut i = 148usize;
    while i < 156 {
        let b = buf[i];
        if b == 0 || b == b' ' {
            i += 1;
            continue;
        }
        if b < b'0' || b > b'7' {
            return false;
        }
        stored = match stored.checked_mul(8).and_then(|v| v.checked_add((b - b'0') as u64)) {
            Some(v) => v,
            None => return false,
        };
        any = true;
        i += 1;
    }
    if !any {
        return false;
    }
    let mut sum = 0u64;
    i = 0;
    while i < 512 {
        let v = if i >= 148 && i < 156 { b' ' } else { buf[i] };
        sum += v as u64;
        i += 1;
    }
    if sum != stored {
        return false;
    }
    info.push("POSIX tar archive");
    info.mime = "application/x-tar";
    info.enc = "binary";
    true
}

fn classify(fd: Option<u64>, buf: &[u8], info: &mut Info) {
    if buf.is_empty() {
        info.push("empty");
        info.mime = "inode/x-empty";
        info.enc = "binary";
        return;
    }
    if buf.len() == 1 {
        info.push("very short file (no magic)");
        info.mime = "application/octet-stream";
        info.enc = "binary";
        return;
    }
    if detect_elf(fd, buf, info) {
        return;
    }
    if detect_png(buf, info) {
        return;
    }
    if detect_gif(buf, info) {
        return;
    }
    if detect_pdf(buf, info) {
        return;
    }
    if detect_bzip2(buf, info) {
        return;
    }
    if detect_xz(buf, info) {
        return;
    }
    if detect_gzip(buf, info) {
        return;
    }
    if detect_jpeg(buf, info) {
        return;
    }
    if detect_zip(buf, info) {
        return;
    }
    if detect_tar(buf, info) {
        return;
    }
    if detect_text(buf, info) {
        return;
    }
    info.push("data");
    info.mime = "application/octet-stream";
    info.enc = "binary";
}

fn open_error(info: &mut Info, op: &[u8], reason: &str) {
    info.err = true;
    info.push("cannot open `");
    info.push_bytes(op);
    info.push("' (");
    info.push(reason);
    info.push(")");
    info.mime = "application/octet-stream";
    info.enc = "binary";
}

fn inspect(shell: &Shell, op: &[u8], stdin: &mut Stdin, info: &mut Info) {
    if op.len() == 1 && op[0] == b'-' {
        let mut buf = [0u8; READ_CAP];
        let mut total = 0usize;
        while total < READ_CAP {
            let n = stdin.read(&mut buf[total..]);
            if n == 0 {
                break;
            }
            total += n;
        }
        classify(None, &buf[..total], info);
        return;
    }
    if op.is_empty() {
        open_error(info, op, "No such file or directory");
        return;
    }
    let mut abs = [0u8; PATH_MAX];
    let n = shell.abs_path(op, &mut abs);
    if n == 0 {
        open_error(info, op, "No such file or directory");
        return;
    }
    let ap = to_str(&abs[..n]);
    match fs::stat(ap) {
        None => {
            if fs::stat_code(ap) == fs::ERR_DENIED {
                open_error(info, op, "Permission denied");
            } else {
                open_error(info, op, "No such file or directory");
            }
            return;
        }
        Some(st) if st.mode == fs::MODE_DIR => {
            info.push("directory");
            info.mime = "inode/directory";
            info.enc = "binary";
            return;
        }
        Some(_) => {}
    }
    match fs::open(ap, false) {
        None => {
            open_error(info, op, "Permission denied");
        }
        Some(fd) => {
            let mut buf = [0u8; READ_CAP];
            let mut total = 0usize;
            while total < READ_CAP {
                let r = fs::read(fd, &mut buf[total..]);
                if r <= 0 {
                    break;
                }
                total += r as usize;
            }
            classify(Some(fd), &buf[..total], info);
            fs::close(fd);
        }
    }
}

struct LongOpt {
    name: &'static [u8],
    kind: u8,
}

// kind: 0 unsupported, 1 help, 2 version, 3 brief, 4 mime-both,
// 5 mime-type, 6 mime-encoding, 7 no-pad, 8 print0, 9 separator,
// 10..=15 accepted no-op compatibility options.
const LONG_OPTS: [LongOpt; 30] = [
    LongOpt { name: b"help", kind: 1 },
    LongOpt { name: b"version", kind: 2 },
    LongOpt { name: b"magic-file", kind: 0 },
    LongOpt { name: b"uncompress", kind: 0 },
    LongOpt { name: b"uncompress-noreport", kind: 0 },
    LongOpt { name: b"brief", kind: 3 },
    LongOpt { name: b"checking-printout", kind: 0 },
    LongOpt { name: b"exclude", kind: 0 },
    LongOpt { name: b"exclude-quiet", kind: 0 },
    LongOpt { name: b"files-from", kind: 0 },
    LongOpt { name: b"separator", kind: 9 },
    LongOpt { name: b"mime", kind: 4 },
    LongOpt { name: b"apple", kind: 0 },
    LongOpt { name: b"extension", kind: 0 },
    LongOpt { name: b"mime-type", kind: 5 },
    LongOpt { name: b"mime-encoding", kind: 6 },
    LongOpt { name: b"keep-going", kind: 12 },
    LongOpt { name: b"list", kind: 0 },
    LongOpt { name: b"dereference", kind: 10 },
    LongOpt { name: b"no-dereference", kind: 11 },
    LongOpt { name: b"no-buffer", kind: 13 },
    LongOpt { name: b"no-pad", kind: 7 },
    LongOpt { name: b"print0", kind: 8 },
    LongOpt { name: b"preserve-date", kind: 14 },
    LongOpt { name: b"parameter", kind: 0 },
    LongOpt { name: b"raw", kind: 0 },
    LongOpt { name: b"special-files", kind: 0 },
    LongOpt { name: b"no-sandbox", kind: 15 },
    LongOpt { name: b"compile", kind: 0 },
    LongOpt { name: b"debug", kind: 0 },
];

fn long_matches(name: &[u8], key: &[u8]) -> bool {
    name.len() >= key.len() && &name[..key.len()] == key
}

fn bad_usage(out: &mut dyn Sink) -> i32 {
    out.write(FILE_SHORT_USAGE.as_bytes());
    1
}

fn unsupported_long(out: &mut dyn Sink, name: &[u8]) -> i32 {
    out.write(b"file: option '--");
    out.write(name);
    out.write(b"' is not supported by nsh file\n");
    1
}

fn emit(
    info: &Info,
    label: &[u8],
    op_len: usize,
    maxlen: usize,
    brief: bool,
    mime_type: bool,
    mime_enc: bool,
    no_pad: bool,
    print0: bool,
    sep: &[u8],
    out: &mut dyn Sink,
) {
    if !brief && !(op_len == 0 && info.err) {
        out.write(label);
        if print0 {
            out.write(&[0]);
        }
        out.write(sep);
        let pad = if no_pad {
            1usize
        } else {
            maxlen.saturating_sub(op_len) + 1
        };
        let mut p = 0usize;
        while p < pad {
            out.write(b" ");
            p += 1;
        }
    }
    if info.err || (!mime_type && !mime_enc) {
        out.write(&info.desc[..info.dlen]);
    } else if mime_type && mime_enc {
        out.write(info.mime.as_bytes());
        out.write(b"; charset=");
        out.write(info.enc.as_bytes());
    } else if mime_type {
        out.write(info.mime.as_bytes());
    } else {
        out.write(info.enc.as_bytes());
    }
    out.write(b"\n");
}

pub(super) fn cmd_file(
    shell: &mut Shell,
    cmd: &Cmd,
    stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    let mut brief = false;
    let mut mime_type = false;
    let mut mime_enc = false;
    let mut no_pad = false;
    let mut print0 = false;
    let mut sep: &[u8] = b":";
    let mut ops: [&[u8]; 40] = [b""; 40];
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
            let mut exact: Option<usize> = None;
            let mut i = 0usize;
            while i < LONG_OPTS.len() {
                if LONG_OPTS[i].name == key {
                    exact = Some(i);
                    break;
                }
                i += 1;
            }
            let only = match exact {
                Some(i) => i,
                None => {
                    let mut count = 0usize;
                    let mut pick = 0usize;
                    let mut j = 0usize;
                    while j < LONG_OPTS.len() {
                        if long_matches(LONG_OPTS[j].name, key) {
                            if count == 0 {
                                pick = j;
                            }
                            count += 1;
                        }
                        j += 1;
                    }
                    if count == 0 {
                        out.write(b"file: unrecognized option '");
                        out.write(a);
                        out.write(b"'\n");
                        return bad_usage(out);
                    }
                    if count > 1 {
                        out.write(b"file: option '");
                        out.write(a);
                        out.write(b"' is ambiguous; possibilities:");
                        let mut m = 0usize;
                        while m < LONG_OPTS.len() {
                            if long_matches(LONG_OPTS[m].name, key) {
                                out.write(b" '--");
                                out.write(LONG_OPTS[m].name);
                                out.write(b"'");
                            }
                            m += 1;
                        }
                        out.write(b"\n");
                        return bad_usage(out);
                    }
                    pick
                }
            };
            let opt = &LONG_OPTS[only];
            if opt.kind == 0 {
                return unsupported_long(out, opt.name);
            }
            if opt.kind == 9 {
                if eq.is_some() {
                    sep = &body[q + 1..];
                } else if k + 1 < cmd.argc {
                    k += 1;
                    sep = cmd.argv[k];
                } else {
                    out.write(b"file: option '--separator' requires an argument\n");
                    return bad_usage(out);
                }
            } else {
                if eq.is_some() {
                    out.write(b"file: option '--");
                    out.write(opt.name);
                    out.write(b"' doesn't allow an argument\n");
                    return bad_usage(out);
                }
                match opt.kind {
                    1 => {
                        out.write(FILE_HELP.as_bytes());
                        return 0;
                    }
                    2 => {
                        out.write(VERSION.as_bytes());
                        return 0;
                    }
                    3 => brief = true,
                    4 => {
                        mime_type = true;
                        mime_enc = true;
                    }
                    5 => mime_type = true,
                    6 => mime_enc = true,
                    7 => no_pad = true,
                    8 => print0 = true,
                    _ => {}
                }
            }
            k += 1;
            continue;
        }
        if !opts_done && a.len() > 1 && a[0] == b'-' {
            let mut p = 1usize;
            while p < a.len() {
                let ch = a[p];
                match ch {
                    b'b' => brief = true,
                    b'i' => {
                        mime_type = true;
                        mime_enc = true;
                    }
                    b'N' => no_pad = true,
                    b'0' => print0 = true,
                    b'L' | b'h' | b'n' | b'S' | b'k' | b'p' | b'Z' => {}
                    b'v' => {
                        out.write(VERSION.as_bytes());
                        return 0;
                    }
                    b'F' => {
                        if p + 1 < a.len() {
                            sep = &a[p + 1..];
                        } else if k + 1 < cmd.argc {
                            k += 1;
                            sep = cmd.argv[k];
                        } else {
                            out.write(b"file: option requires an argument -- 'F'\n");
                            return bad_usage(out);
                        }
                        break;
                    }
                    b'c' | b'C' | b'd' | b'e' | b'f' | b'l' | b'm' | b'P' | b'r'
                    | b's' | b'z' => {
                        out.write(b"file: option '-");
                        out.write(&[ch]);
                        out.write(b"' is not supported by nsh file\n");
                        return 1;
                    }
                    _ => {
                        out.write(b"file: invalid option -- '");
                        out.write(&[ch]);
                        out.write(b"'\n");
                        return bad_usage(out);
                    }
                }
                p += 1;
            }
            k += 1;
            continue;
        }
        if nops < ops.len() {
            ops[nops] = a;
            nops += 1;
        }
        k += 1;
    }

    if nops == 0 {
        return bad_usage(out);
    }
    let mut maxlen = 0usize;
    let mut i = 0usize;
    while i < nops {
        if ops[i].len() > maxlen {
            maxlen = ops[i].len();
        }
        i += 1;
    }
    i = 0;
    while i < nops {
        let op = ops[i];
        let label = if op.len() == 1 && op[0] == b'-' {
            b"/dev/stdin" as &[u8]
        } else {
            op
        };
        let mut info = Info::new();
        inspect(shell, op, stdin, &mut info);
        emit(
            &info, label, op.len(), maxlen, brief, mime_type, mime_enc, no_pad, print0, sep, out,
        );
        i += 1;
    }
    0
}