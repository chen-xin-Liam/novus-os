//! `shred`: overwrite files repeatedly (GNU coreutils 8.32 subset).
//!
//! Supported options: `-f/--force` (accepted; Novus has no permission bits to
//! change), `-n/--iterations=N`, `-s/--size=N` (GNU size suffixes), `-u` and
//! `--remove[=unlink|wipe|wipesync]`, `-x/--exact`, `-z/--zero`, `-v/--verbose`,
//! `--random-source=FILE`, `--help` and `--version`.
//!
//! Follows GNU shred's layout for regular files: a small file first gets a
//! silent pass over its original byte count (`i_size`, covering the inode) and
//! then the rounded-up block-sized passes; `-s`/`-x` adjust that size exactly
//! as GNU does.  Pass order and deterministic fill patterns come from GNU's
//! `genpattern`/`fillpattern`, with random passes streamed in 4 KiB chunks so
//! memory use stays constant.  A named `--random-source` is a continuous byte
//! stream shared by all operands; running out of bytes aborts the current file
//! before that pass writes anything, matching GNU's `end of file` diagnostic.
//! `-u` truncates, syncs and removes the file once the overwrites finish.

use super::cut;
use super::{to_str, Cmd, Sink, Shell, Stdin, MAX_ARGS, PATH_MAX};
use crate::fs;
use crate::sys;

const SHRED_HELP: &str = "Usage: shred [OPTION]... FILE...\nOverwrite the specified FILE(s) repeatedly, in order to make it harder\nfor even very expensive hardware probing to recover the data.\n\nIf FILE is -, shred standard output.\n\nMandatory arguments to long options are mandatory for short options too.\n  -f, --force    change permissions to allow writing if necessary\n  -n, --iterations=N  overwrite N times instead of the default (3)\n      --random-source=FILE  get random bytes from FILE\n  -s, --size=N   shred this many bytes (suffixes like K, M, G accepted)\n  -u             deallocate and remove file after overwriting\n      --remove[=HOW]  like -u but give control on HOW to delete;  See below\n  -v, --verbose  show progress\n  -x, --exact    do not round file sizes up to the next full block;\n                   this is the default for non-regular files\n  -z, --zero     add a final overwrite with zeros to hide shredding\n      --help     display this help and exit\n      --version  output version information and exit\n\nDelete FILE(s) if --remove (-u) is specified.  The default is not to remove\nthe files because it is common to operate on device files like /dev/hda,\nand those files usually should not be removed.\nThe optional HOW parameter indicates how to remove a directory entry:\n'unlink' => use a standard unlink call.\n'wipe' => also first obfuscate bytes in the name.\n'wipesync' => also sync each obfuscated byte to disk.\nThe default mode is 'wipesync', but note it can be expensive.\n\nCAUTION: shred assumes the file system and hardware overwrite data in place.\nAlthough this is common, many platforms operate otherwise.  Also, backups\nand mirrors may contain unremovable copies that will let a shredded file\nbe recovered later.  See the GNU coreutils manual for details.\n\nGNU coreutils online help: <https://www.gnu.org/software/coreutils/>\nReport any translation bugs to <https://translationproject.org/team/>\nFull documentation <https://www.gnu.org/software/coreutils/shred>\nor available locally via: info '(coreutils) shred invocation'\n";

const CHUNK: usize = 4096;

fn puts(out: &mut dyn Sink, s: &str) {
    out.write(s.as_bytes());
}

fn putb(out: &mut dyn Sink, b: &[u8]) {
    out.write(b);
}

fn put_u64(out: &mut dyn Sink, mut v: u64) {
    if v == 0 {
        out.write(b"0");
        return;
    }
    let mut buf = [0u8; 20];
    let mut i = buf.len();
    while v > 0 {
        i -= 1;
        buf[i] = b'0' + (v % 10) as u8;
        v /= 10;
    }
    out.write(&buf[i..]);
}

fn errno_text(code: i64) -> &'static str {
    match code {
        sys::SVC_EINVAL => "Invalid argument",
        sys::SVC_EACCES => "Permission denied",
        sys::SVC_EPERM => "Operation not permitted",
        sys::SVC_EBUSY => "Device or resource busy",
        sys::SVC_ENOSPC => "No space left on device",
        sys::SVC_EEXIST => "File exists",
        sys::SVC_ENOENT => "No such file or directory",
        sys::SVC_EFBIG => "File too large",
        sys::SVC_ENOTSUP => "Operation not supported",
        sys::SVC_ELOOP => "Too many levels of symbolic links",
        sys::SVC_ENAMETOOLONG => "File name too long",
        sys::SVC_ENOTDIR => "Not a directory",
        sys::SVC_EISDIR => "Is a directory",
        sys::SVC_EXDEV => "Invalid cross-device link",
        sys::SVC_ENOTEMPTY => "Directory not empty",
        sys::SVC_EIO => "Input/output error",
        sys::SVC_EMFILE => "Too many open files",
        sys::SVC_EROFS => "Read-only file system",
        sys::SVC_ESPIPE => "Illegal seek",
        _ => "Input/output error",
    }
}

fn try_help(out: &mut dyn Sink) {
    puts(out, "Try 'shred --help' for more information.\n");
}

#[derive(Clone, Copy, PartialEq)]
enum NumErr {
    Invalid,
    Overflow,
}

fn is_c_space(b: u8) -> bool {
    matches!(b, b' ' | b'\t' | b'\n' | 0x0b | 0x0c | b'\r')
}

fn parse_num(s: &[u8]) -> Result<u64, NumErr> {
    let mut i = 0usize;
    while i < s.len() && is_c_space(s[i]) {
        i += 1;
    }
    if i < s.len() && s[i] == b'+' {
        i += 1;
    }
    if i >= s.len() || s[i] < b'0' || s[i] > b'9' {
        return Err(NumErr::Invalid);
    }
    let mut v = 0u64;
    let mut overflow = false;
    while i < s.len() && s[i] >= b'0' && s[i] <= b'9' {
        match v.checked_mul(10).and_then(|x| x.checked_add((s[i] - b'0') as u64)) {
            Some(x) => v = x,
            None => overflow = true,
        }
        i += 1;
    }
    if i != s.len() {
        return Err(NumErr::Invalid);
    }
    if overflow || v > 0x3fff_ffff_ffff_ffff {
        return Err(NumErr::Overflow);
    }
    Ok(v)
}

fn parse_size(s: &[u8]) -> Result<u64, NumErr> {
    let mut i = 0usize;
    while i < s.len() && is_c_space(s[i]) {
        i += 1;
    }
    if i < s.len() && s[i] == b'+' {
        i += 1;
    }
    let mut v = 0u64;
    let mut digits = 0usize;
    let mut overflow = false;
    while i < s.len() && s[i] >= b'0' && s[i] <= b'9' {
        match v.checked_mul(10).and_then(|x| x.checked_add((s[i] - b'0') as u64)) {
            Some(x) => v = x,
            None => overflow = true,
        }
        i += 1;
        digits += 1;
    }
    if digits == 0 {
        return Err(NumErr::Invalid);
    }
    let suf = &s[i..];
    let mult: u64 = match suf {
        b"" => 1,
        b"b" => 512,
        b"c" => 1,
        b"w" => 2,
        b"k" | b"K" | b"KiB" => 1024,
        b"kB" | b"KB" => 1000,
        b"M" | b"MiB" => 1024 * 1024,
        b"MB" => 1_000_000,
        b"G" | b"GiB" => 1024 * 1024 * 1024,
        b"GB" => 1_000_000_000,
        b"T" | b"TiB" => 1024u64 * 1024 * 1024 * 1024,
        b"TB" => 1_000_000_000_000,
        b"P" | b"PiB" => 1024u64 * 1024 * 1024 * 1024 * 1024,
        b"PB" => 1_000_000_000_000_000,
        b"E" | b"EiB" => 1024u64 * 1024 * 1024 * 1024 * 1024 * 1024,
        b"EB" => 1_000_000_000_000_000_000,
        _ => return Err(NumErr::Invalid),
    };
    if overflow {
        return Err(NumErr::Overflow);
    }
    match v.checked_mul(mult) {
        Some(x) if x <= 0x7fff_ffff_ffff_ffff => Ok(x),
        Some(_) => Err(NumErr::Overflow),
        None => Err(NumErr::Overflow),
    }
}

fn num_error(out: &mut dyn Sink, what: &str, val: &[u8], err: NumErr) {
    puts(out, "shred: ");
    puts(out, what);
    puts(out, ": '");
    putb(out, val);
    puts(out, "'");
    if err == NumErr::Overflow {
        puts(out, ": Value too large for defined data type");
    }
    out.write(b"\n");
}

const OPT_EXACT: usize = 0;
const OPT_FORCE: usize = 1;
const OPT_ITERATIONS: usize = 2;
const OPT_SIZE: usize = 3;
const OPT_RANDOM_SOURCE: usize = 4;
const OPT_REMOVE: usize = 5;
const OPT_VERBOSE: usize = 6;
const OPT_ZERO: usize = 7;
const OPT_HELP: usize = 8;
const OPT_VERSION: usize = 9;

#[derive(Clone, Copy, PartialEq)]
enum LongArg {
    No,
    Required,
    Optional,
}

struct LongOpt {
    name: &'static [u8],
    arg: LongArg,
}

const LONG_OPTS: [LongOpt; 10] = [
    LongOpt { name: b"exact", arg: LongArg::No },
    LongOpt { name: b"force", arg: LongArg::No },
    LongOpt { name: b"iterations", arg: LongArg::Required },
    LongOpt { name: b"size", arg: LongArg::Required },
    LongOpt { name: b"random-source", arg: LongArg::Required },
    LongOpt { name: b"remove", arg: LongArg::Optional },
    LongOpt { name: b"verbose", arg: LongArg::No },
    LongOpt { name: b"zero", arg: LongArg::No },
    LongOpt { name: b"help", arg: LongArg::No },
    LongOpt { name: b"version", arg: LongArg::No },
];

fn resolve_long(name: &[u8]) -> Option<usize> {
    let mut exact: Option<usize> = None;
    let mut found: Option<usize> = None;
    let mut count = 0usize;
    for idx in 0..LONG_OPTS.len() {
        let m = LONG_OPTS[idx].name;
        if name.len() <= m.len() && &m[..name.len()] == name {
            count += 1;
            if name.len() == m.len() {
                exact = Some(idx);
            } else if found.is_none() {
                found = Some(idx);
            }
        }
    }
    if exact.is_some() {
        return exact;
    }
    if count == 1 { found } else { None }
}

fn long_is_ambiguous(name: &[u8]) -> bool {
    let mut exact = false;
    let mut count = 0usize;
    for idx in 0..LONG_OPTS.len() {
        let m = LONG_OPTS[idx].name;
        if name.len() <= m.len() && &m[..name.len()] == name {
            count += 1;
            if name.len() == m.len() {
                exact = true;
            }
        }
    }
    !exact && count > 1
}

fn next_rand(state: &mut u64) -> u64 {
    let mut x = *state;
    if x == 0 {
        x = 0x9e3779b97f4a7c15;
    }
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    *state = x;
    x.wrapping_mul(0x2545f4914f6cdd1d)
}

/* GNU shred's periodic fill patterns: 3-byte repeating cell (possibly with
 * the first bit of every 512-byte sector inverted).  `-1` means a random
 * pass, handled by the caller. */
fn pattern_cell(ptype: i32) -> [u8; 3] {
    let bits = (ptype & 0xfff) as u32;
    let full = bits | (bits << 12);
    [((full >> 4) & 255) as u8, ((full >> 8) & 255) as u8, (full & 255) as u8]
}

fn fill_pattern_at(buf: &mut [u8], ptype: i32, start: u64) {
    let cell = pattern_cell(ptype);
    let invert = (ptype & 0x1000) != 0;
    let mut i = 0usize;
    while i < buf.len() {
        let pos = start + i as u64;
        let mut b = cell[(pos % 3) as usize];
        if invert && pos % 512 == 0 {
            b ^= 0x80;
        }
        buf[i] = b;
        i += 1;
    }
}

fn pattern_name(ptype: i32) -> [u8; 6] {
    if ptype < 0 {
        return *b"random";
    }
    let c = pattern_cell(ptype);
    const HEX: &[u8; 16] = b"0123456789abcdef";
    let mut r = [b'0'; 6];
    let mut i = 0usize;
    while i < 3 {
        r[i * 2] = HEX[(c[i] >> 4) as usize];
        r[i * 2 + 1] = HEX[(c[i] & 15) as usize];
        i += 1;
    }
    r
}

const GNU_PATTERNS: &[i32] = &[
    -2, 2, 0x000, 0xFFF, 2, 0x555, 0xAAA, -1,
    6, 0x249, 0x492, 0x6DB, 0x924, 0xB6D, 0xDB6,
    12, 0x111, 0x222, 0x333, 0x444, 0x666, 0x777, 0x888, 0x999, 0xBBB, 0xCCC,
    0xDDD, 0xEEE, -1,
    8, 0x1000, 0x1249, 0x1492, 0x16DB, 0x1924, 0x1B6D, 0x1DB6, 0x1FFF,
    14, 0x1111, 0x1222, 0x1333, 0x1444, 0x1555, 0x1666, 0x1777, 0x1888,
    0x1999, 0x1AAA, 0x1BBB, 0x1CCC, 0x1DDD, 0x1EEE, -1,
    0,
];

struct RandSrc {
    fd: u64,
    name: [u8; PATH_MAX],
    nlen: usize,
    is_dir: bool,
    failed: bool,
    bitbuf: u32,
    bits_left: u32,
}

fn rand_err(out: &mut dyn Sink, rs: &RandSrc, what: &str) {
    puts(out, "shred: ");
    cut::quote_to(out, &rs.name[..rs.nlen]);
    puts(out, ": ");
    puts(out, what);
    out.write(b"\n");
}

/* Fill a buffer from a named --random-source.  A short read is an error for
 * the whole chunk (GNU randread aborts the pass before writing it). */
fn rand_fill(rs: &mut RandSrc, buf: &mut [u8], out: &mut dyn Sink) -> bool {
    if rs.failed {
        return false;
    }
    if rs.is_dir {
        rand_err(out, rs, "read error: Is a directory");
        rs.failed = true;
        return false;
    }
    let mut got = 0usize;
    while got < buf.len() {
        let r = fs::read(rs.fd, &mut buf[got..]);
        if r < 0 {
            rand_read_error(out, rs, r);
            rs.failed = true;
            return false;
        }
        if r == 0 {
            rand_err(out, rs, "end of file");
            rs.failed = true;
            return false;
        }
        got += r as usize;
    }
    true
}

fn rand_read_error(out: &mut dyn Sink, rs: &RandSrc, code: i64) {
    puts(out, "shred: ");
    cut::quote_to(out, &rs.name[..rs.nlen]);
    puts(out, ": read error: ");
    puts(out, errno_text(code));
    out.write(b"\n");
}

/* Earlier draft helper fixed to print the errno text after the prefix. */
fn rand_byte(rs: &mut RandSrc, out: &mut dyn Sink) -> Option<u8> {
    let mut b = [0u8; 1];
    if rs.is_dir {
        rand_err(out, rs, "read error: Is a directory");
        rs.failed = true;
        return None;
    }
    loop {
        let r = fs::read(rs.fd, &mut b);
        if r < 0 {
            rand_read_error(out, rs, r);
            rs.failed = true;
            return None;
        }
        if r == 0 {
            rand_err(out, rs, "end of file");
            rs.failed = true;
            return None;
        }
        return Some(b[0]);
    }
}

/* GNU randint_genmax: consume just enough bits for a uniform choice; bits are
 * pulled from the random-source byte stream (MSB first inside each byte). */
fn rand_choose(rs: &mut Option<RandSrc>, state: &mut u64, out: &mut dyn Sink, choices: u64) -> Option<u64> {
    if choices <= 1 {
        return Some(0);
    }
    let genmax = choices - 1;
    let mut nbits = 0u32;
    while (1u64 << nbits) <= genmax && nbits < 63 {
        nbits += 1;
    }
    let mask = if nbits >= 64 { u64::MAX } else { (1u64 << nbits) - 1 };
    let mut tries = 0u32;
    loop {
        let raw: u64;
        if let Some(src) = rs.as_mut() {
            let mut v = 0u64;
            let mut k = 0u32;
            while k < nbits {
                if src.bits_left == 0 {
                    match rand_byte(src, out) {
                        Some(b) => {
                            src.bitbuf = b as u32;
                            src.bits_left = 8;
                        }
                        None => return None,
                    }
                }
                src.bits_left -= 1;
                let bit = src.bitbuf & 1;
                src.bitbuf >>= 1;
                v = (v << 1) | bit as u64;
                k += 1;
            }
            raw = v;
        } else {
            raw = next_rand(state) & mask;
        }
        if raw <= genmax {
            return Some(raw);
        }
        tries += 1;
        if tries > 512 {
            return Some(raw % choices);
        }
    }
}

fn genpattern(dest: &mut [i32], s: &mut Option<RandSrc>, state: &mut u64, out: &mut dyn Sink) -> bool {
    let num = dest.len();
    if num == 0 {
        return true;
    }
    let mut i = 0usize;
    while i < num {
        dest[i] = 0;
        i += 1;
    }
    let mut randpasses = 0usize;
    let mut d = 0usize;
    let mut n = num;
    let mut pi = 0usize;
    loop {
        if pi >= GNU_PATTERNS.len() {
            pi = 0;
        }
        let k = GNU_PATTERNS[pi];
        pi += 1;
        if k == 0 {
            pi = 0;
            continue;
        }
        if k < 0 {
            let kk = (-k) as usize;
            if kk >= n {
                randpasses += n;
                break;
            }
            randpasses += kk;
            n -= kk;
        } else {
            let ku = k as usize;
            if ku <= n {
                /* copy the pattern group verbatim */
                let mut j = 0usize;
                while j < ku {
                    if pi + j < GNU_PATTERNS.len() {
                        dest[d] = GNU_PATTERNS[pi + j];
                        d += 1;
                    }
                    j += 1;
                }
                pi += ku;
                n -= ku;
            } else if n < 2 || 3 * n < ku {
                randpasses += n;
                break;
            } else {
                let mut remain = ku;
                while n > 0 && pi < GNU_PATTERNS.len() {
                    let pick = if n == remain {
                        Some(0)
                    } else {
                        rand_choose(s, state, out, remain as u64)
                    };
                    let choose = match pick {
                        Some(v) => v,
                        None => return false,
                    };
                    if n == remain || choose < n as u64 {
                        dest[d] = GNU_PATTERNS[pi];
                        d += 1;
                        n -= 1;
                    }
                    pi += 1;
                    remain -= 1;
                }
                break;
            }
        }
    }
    let mut top = num - randpasses;
    let mut rp = randpasses;
    let mut accum: usize;
    if rp == 0 {
        /* Nothing to shuffle; top must equal num. */
        return true;
    }
    rp -= 1;
    accum = rp;
    let mut idx = 0usize;
    while idx < num {
        if accum <= rp {
            accum += num - 1;
            if top < num {
                dest[top] = dest[idx];
            }
            top += 1;
            dest[idx] = -1;
        } else {
            let span = top - idx;
            if span > 1 {
                let ch = match rand_choose(s, state, out, span as u64) {
                    Some(v) => v,
                    None => return false,
                };
                let swap = idx + ch as usize;
                if swap < num {
                    let k = dest[idx];
                    dest[idx] = dest[swap];
                    dest[swap] = k;
                }
            }
        }
        accum -= rp;
        idx += 1;
    }
    true
}

fn verbose_pass(out: &mut dyn Sink, name: &[u8], idx: u64, total: u64, ptype: i32) {
    let pn = pattern_name(ptype);
    puts(out, "shred: ");
    putb(out, name);
    puts(out, ": pass ");
    put_u64(out, idx);
    out.write(b"/");
    put_u64(out, total);
    out.write(b" (");
    putb(out, &pn);
    puts(out, ")...\n");
}

/* Result of one dopass call: 0 ok, 1 write error (continue other passes),
 * -1 fatal (random-source error: GNU jumps out of do_wipefd before -u). */
fn write_pass_fd(
    fd: u64,
    size: u64,
    ptype: i32,
    rsrc: &mut Option<RandSrc>,
    state: &mut u64,
    out: &mut dyn Sink,
) -> i32 {
    let mut buf = [0u8; CHUNK];
    let _ = fs::lseek(fd, 0, fs::SEEK_SET);
    let mut off = 0u64;
    let mut write_err = false;
    while off < size {
        let n = if size - off > CHUNK as u64 { CHUNK } else { (size - off) as usize };
        if ptype < 0 {
            if let Some(src) = rsrc.as_mut() {
                if !rand_fill(src, &mut buf[..n], out) {
                    return -1;
                }
            } else {
                let mut i = 0usize;
                while i < n {
                    let r = next_rand(state).to_le_bytes();
                    let mut k = 0usize;
                    while k < 8 && i < n {
                        buf[i] = r[k];
                        i += 1;
                        k += 1;
                    }
                }
            }
        } else {
            fill_pattern_at(&mut buf[..n], ptype, off);
        }
        if !fs::write_all(fd, &buf[..n]) {
            puts(out, "shred: ");
            put_u64(out, off);
            puts(out, ": write error\n");
            write_err = true;
            break;
        }
        off += n as u64;
    }
    if write_err { 1 } else { 0 }
}

struct ShredOpts {
    iterations: u64,
    size: Option<u64>,
    remove: bool,
    exact: bool,
    zero: bool,
    verbose: bool,
    force: bool,
    random_source: Option<[u8; PATH_MAX]>,
    random_len: usize,
}

fn shred_one(
    shell: &mut Shell,
    opts: &ShredOpts,
    name: &[u8],
    rsrc: &mut Option<RandSrc>,
    out: &mut dyn Sink,
) -> i32 {
    if name == b"-" {
        puts(out, "shred: -: invalid file type\n");
        return 1;
    }
    let mut abs = [0u8; PATH_MAX];
    let n = shell.abs_path(name, &mut abs);
    if n == 0 {
        puts(out, "shred: ");
        putb(out, name);
        puts(out, ": failed to open for writing: File name too long\n");
        return 1;
    }
    let ap = to_str(&abs[..n]);
    let st = fs::stat(ap);
    if let Some(s) = st {
        if s.mode == fs::MODE_DIR {
            puts(out, "shred: ");
            putb(out, name);
            puts(out, ": failed to open for writing: Is a directory\n");
            return 1;
        }
    }
    let st_size = match st {
        Some(s) => s.size,
        None => {
            puts(out, "shred: ");
            putb(out, name);
            puts(out, ": failed to open for writing: No such file or directory\n");
            return 1;
        }
    };
    let mut size: u64;
    let mut i_size: u64 = 0;
    match opts.size {
        Some(v) => {
            size = v;
            let lim = if v < 4096 { v } else { 4096 };
            if st_size < lim {
                i_size = st_size;
            }
        }
        None => {
            if opts.exact {
                size = st_size;
            } else {
                size = st_size;
                if st_size > 0 && st_size < 4096 {
                    i_size = st_size;
                }
                let rem = size % 4096;
                if rem != 0 {
                    size += 4096 - rem;
                }
            }
        }
    }
    let fd = match fs::openat(fs::AT_FDCWD, ap, fs::O_RDWR) {
        Ok(fd) => fd,
        Err(e) => {
            puts(out, "shred: ");
            putb(out, name);
            puts(out, ": failed to open for writing: ");
            puts(out, errno_text(e));
            out.write(b"\n");
            return 1;
        }
    };
    let total_passes = opts.iterations + if opts.zero { 1 } else { 0 };
    let mut state: u64 = 0x243f6a8885a308d3;
    if rsrc.is_none() {
        let seed = match sys::localtime() {
            Some(t) => (t.year as u64) << 48
                | (t.month as u64) << 40
                | (t.day as u64) << 32
                | (t.hour as u64) << 24
                | (t.minute as u64) << 16
                | (t.second as u64) << 8
                | (sys::getpid() & 0xff),
            None => 0x9e3779b97f4a7c15,
        };
        state ^= seed;
        let mut k = 0usize;
        while k < name.len() {
            state = state.rotate_left(5) ^ (name[k] as u64);
            k += 1;
        }
    }
    let iters = if opts.iterations > 4096 { 4096usize } else { opts.iterations as usize };
    let mut passarray = [0i32; 4096];
    if !genpattern(&mut passarray[..iters], rsrc, &mut state, out) {
        fs::close(fd);
        return 1;
    }
    let mut ok = true;
    let mut fatal = false;
    /* GNU's two-stage loop: when the original size is smaller than the block
     * size (or smaller than -s), first run every pass silently over i_size,
     * then run the full block-sized passes. */
    let count = iters + if opts.zero { 1 } else { 0 };
    let stages = if i_size > 0 { 2u32 } else { 1u32 };
    let mut stage = 0u32;
    while stage < stages && !fatal {
        let pass_size = if stage == 0 && i_size > 0 { i_size } else { size };
        let pn_total = if stage == 0 && i_size > 0 {
            0
        } else if opts.verbose {
            total_passes
        } else {
            0
        };
        stage += 1;
        if pass_size == 0 {
            continue;
        }
        let mut i = 0usize;
        while i < count {
            let ptype = if i < iters { passarray[i] } else { 0 };
            if pn_total > 0 {
                verbose_pass(out, name, (i + 1) as u64, pn_total, ptype);
            }
            let r = write_pass_fd(fd, pass_size, ptype, rsrc, &mut state, out);
            if r < 0 {
                ok = false;
                fatal = true;
                break;
            }
            if r > 0 {
                ok = false;
            }
            i += 1;
        }
    }
    let _ = fs::fsync(fd, false);
    if ok && opts.remove && !fatal {
        let mut removed_ok = true;
        if fs::ftruncate(fd, 0) < 0 {
            removed_ok = false;
        }
        let _ = fs::fsync(fd, false);
        fs::close(fd);
        if removed_ok && !fs::unlink(ap) {
            removed_ok = false;
        }
        if !removed_ok {
            puts(out, "shred: ");
            putb(out, name);
            puts(out, ": failed to remove\n");
            return 1;
        }
    } else {
        fs::close(fd);
    }
    if ok { 0 } else { 1 }
}

pub(super) fn cmd_shred(
    shell: &mut Shell,
    cmd: &Cmd,
    _stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    let mut opts = ShredOpts {
        iterations: 3,
        size: None,
        remove: false,
        exact: false,
        zero: false,
        verbose: false,
        force: false,
        random_source: None,
        random_len: 0,
    };
    let mut operands = [0usize; MAX_ARGS];
    let mut nops = 0usize;
    let mut only_operands = false;
    let mut i = 1usize;
    while i < cmd.argc {
        let a = cmd.argv[i];
        if !only_operands && a == b"--" {
            only_operands = true;
            i += 1;
            continue;
        }
        if !only_operands && a.len() >= 2 && a[0] == b'-' && a[1] == b'-' {
            let body = &a[2..];
            let mut eq_at: Option<usize> = None;
            let mut k = 0usize;
            while k < body.len() {
                if body[k] == b'=' {
                    eq_at = Some(k);
                    break;
                }
                k += 1;
            }
            let name = if let Some(e) = eq_at { &body[..e] } else { body };
            let eq_val = eq_at.map(|e| &body[e + 1..]);
            if long_is_ambiguous(name) {
                puts(out, "shred: option '");
                putb(out, a);
                puts(out, "' is ambiguous; possibilities:");
                let mut t = 0usize;
                while t < LONG_OPTS.len() {
                    let m = LONG_OPTS[t].name;
                    if name.len() <= m.len() && &m[..name.len()] == name {
                        puts(out, " '--");
                        putb(out, m);
                        puts(out, "'");
                    }
                    t += 1;
                }
                out.write(b"\n");
                try_help(out);
                return 1;
            }
            let which = match resolve_long(name) {
                Some(w) => w,
                None => {
                    puts(out, "shred: unrecognized option '");
                    putb(out, a);
                    puts(out, "'\n");
                    try_help(out);
                    return 1;
                }
            };
            if LONG_OPTS[which].arg == LongArg::No && eq_at.is_some() {
                puts(out, "shred: option '--");
                putb(out, LONG_OPTS[which].name);
                puts(out, "' doesn't allow an argument\n");
                try_help(out);
                return 1;
            }
            if which == OPT_HELP {
                puts(out, SHRED_HELP);
                return 0;
            } else if which == OPT_VERSION {
                puts(out, "shred (Novus OS nsh) 1.0\n");
                return 0;
            } else if which == OPT_FORCE {
                opts.force = true;
            } else if which == OPT_EXACT {
                opts.exact = true;
            } else if which == OPT_ZERO {
                opts.zero = true;
            } else if which == OPT_VERBOSE {
                opts.verbose = true;
            } else if which == OPT_REMOVE {
                if let Some(v) = eq_val {
                    const REMOVE_VALS: [&[u8]; 3] = [b"unlink", b"wipe", b"wipesync"];
                    let mut exact: Option<usize> = None;
                    let mut found: Option<usize> = None;
                    let mut cnt = 0usize;
                    let mut q = 0usize;
                    while q < 3 {
                        let m = REMOVE_VALS[q];
                        if v.len() <= m.len() && &m[..v.len()] == v {
                            cnt += 1;
                            if v.len() == m.len() {
                                exact = Some(q);
                            } else if found.is_none() {
                                found = Some(q);
                            }
                        }
                        q += 1;
                    }
                    if exact.is_none() && cnt != 1 {
                        if cnt > 1 {
                            puts(out, "shred: ambiguous argument '");
                        } else {
                            puts(out, "shred: invalid argument '");
                        }
                        putb(out, v);
                        puts(out, "' for '--remove'\nValid arguments are:\n  - 'unlink'\n  - 'wipe'\n  - 'wipesync'\n");
                        try_help(out);
                        return 1;
                    }
                }
                opts.remove = true;
            } else if which == OPT_ITERATIONS || which == OPT_SIZE || which == OPT_RANDOM_SOURCE {
                let val: &[u8] = if let Some(v) = eq_val {
                    v
                } else if i + 1 < cmd.argc {
                    i += 1;
                    cmd.argv[i]
                } else {
                    puts(out, "shred: option '--");
                    putb(out, LONG_OPTS[which].name);
                    puts(out, "' requires an argument\n");
                    try_help(out);
                    return 1;
                };
                if which == OPT_ITERATIONS {
                    match parse_num(val) {
                        Ok(v) => opts.iterations = v,
                        Err(e) => {
                            num_error(out, "invalid number of passes", val, e);
                            return 1;
                        }
                    }
                } else if which == OPT_SIZE {
                    match parse_size(val) {
                        Ok(v) => opts.size = Some(v),
                        Err(e) => {
                            num_error(out, "invalid file size", val, e);
                            return 1;
                        }
                    }
                } else {
                    if val.len() >= PATH_MAX {
                        puts(out, "shred: random source path too long\n");
                        return 1;
                    }
                    if let Some(old) = opts.random_source {
                        if &old[..opts.random_len] != val {
                            puts(out, "shred: multiple random sources specified\n");
                            return 1;
                        }
                    }
                    let mut rb = [0u8; PATH_MAX];
                    let mut q = 0usize;
                    while q < val.len() {
                        rb[q] = val[q];
                        q += 1;
                    }
                    opts.random_source = Some(rb);
                    opts.random_len = val.len();
                }
            }
            i += 1;
            continue;
        }
        if !only_operands && a.len() >= 2 && a[0] == b'-' {
            let mut k = 1usize;
            let mut used_next = false;
            while k < a.len() {
                let c = a[k];
                match c {
                    b'f' => { opts.force = true; k += 1; }
                    b'x' => { opts.exact = true; k += 1; }
                    b'z' => { opts.zero = true; k += 1; }
                    b'v' => { opts.verbose = true; k += 1; }
                    b'u' => { opts.remove = true; k += 1; }
                    b'n' | b's' => {
                        let val: &[u8] = if k + 1 < a.len() {
                            &a[k + 1..]
                        } else if i + 1 < cmd.argc {
                            used_next = true;
                            cmd.argv[i + 1]
                        } else {
                            puts(out, "shred: option requires an argument -- '");
                            out.write(&[c]);
                            puts(out, "'\n");
                            try_help(out);
                            return 1;
                        };
                        if c == b'n' {
                            match parse_num(val) {
                                Ok(v) => opts.iterations = v,
                                Err(e) => {
                                    num_error(out, "invalid number of passes", val, e);
                                    return 1;
                                }
                            }
                        } else {
                            match parse_size(val) {
                                Ok(v) => opts.size = Some(v),
                                Err(e) => {
                                    num_error(out, "invalid file size", val, e);
                                    return 1;
                                }
                            }
                        }
                        k = a.len();
                    }
                    _ => {
                        puts(out, "shred: invalid option -- '");
                        out.write(&[c]);
                        puts(out, "'\n");
                        try_help(out);
                        return 1;
                    }
                }
            }
            i += 1;
            if used_next {
                i += 1;
            }
            continue;
        }
        operands[nops] = i;
        nops += 1;
        i += 1;
    }
    if nops == 0 {
        puts(out, "shred: missing file operand\n");
        try_help(out);
        return 1;
    }
    /* GNU opens the random source once before processing any operand. */
    let mut rsrc: Option<RandSrc> = None;
    if let Some(rb) = opts.random_source {
        let src = &rb[..opts.random_len];
        if src.is_empty() {
            puts(out, "shred: ");
            cut::put_filename(out, src);
            puts(out, ": No such file or directory\n");
            return 1;
        }
        let mut rabs = [0u8; PATH_MAX];
        let rn = shell.abs_path(src, &mut rabs);
        if rn == 0 {
            puts(out, "shred: ");
            cut::put_filename(out, src);
            puts(out, ": No such file or directory\n");
            return 1;
        }
        let rp = to_str(&rabs[..rn]);
        let rst = fs::stat(rp);
        if rst.is_none() {
            puts(out, "shred: ");
            cut::put_filename(out, src);
            puts(out, ": No such file or directory\n");
            return 1;
        }
        let mut rs = RandSrc {
            fd: u64::MAX,
            name: rb,
            nlen: opts.random_len,
            is_dir: matches!(rst, Some(s) if s.mode == fs::MODE_DIR),
            failed: false,
            bitbuf: 0,
            bits_left: 0,
        };
        if !rs.is_dir {
            match fs::openat(fs::AT_FDCWD, rp, fs::O_RDONLY) {
                Ok(fd) => rs.fd = fd,
                Err(e) => {
                    puts(out, "shred: ");
                    cut::put_filename(out, src);
                    puts(out, ": ");
                    puts(out, errno_text(e));
                    out.write(b"\n");
                    return 1;
                }
            }
        }
        rsrc = Some(rs);
    }
    let mut status = 0i32;
    let mut k = 0usize;
    while k < nops {
        if shred_one(shell, &opts, cmd.argv[operands[k]], &mut rsrc, out) != 0 {
            status = 1;
        }
        k += 1;
    }
    if let Some(rs) = rsrc {
        if rs.fd != u64::MAX {
            fs::close(rs.fd);
        }
    }
    status
}
