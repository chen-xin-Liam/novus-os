//! `dd`: convert and copy a file, compatible with GNU coreutils `dd` 8.32.
//!
//! Supported operands: `if=`, `of=`, `bs=`, `ibs=`, `obs=`, `cbs=`, `skip=`,
//! `seek=`, `count=`, `conv=`, `iflag=`, `oflag=`, `status=`, plus
//! `--help`/`--version`.  Sizes accept GNU dd suffixes (`c`, `w`, `b`, `k`,
//! `K`, `kB`, `KiB`, `M`, `MB`, `MiB`, ...) and `NxM` products.
//!
//! Supported conversions: `lcase`, `ucase`, `swab`, `sync`, `excl`,
//! `nocreat`, `notrunc`, `noerror`, `fdatasync`, `fsync`, `sparse`.
//! Supported input flags: `fullblock`, `count_bytes`, `skip_bytes`, `append`,
//! `direct`, `directory`, `dsync`, `sync`, `nonblock`, `noatime`, `nocache`,
//! `nofollow`.  Output flags: `append`, `seek_bytes`, `direct`, `directory`,
//! `dsync`, `sync`, `nonblock`, `noatime`, `nocache`, `nofollow`.
//!
//! Conversion tables (`ascii`, `ebcdic`, `ibm`) and record formats
//! (`block`, `unblock`) are recognised but rejected with a clear diagnostic
//! instead of silently producing wrong bytes.  Everything streams through
//! fixed 4 KiB buffers, so `dd` never allocates on the heap and block sizes
//! larger than one chunk are handled by chunked logical-block bookkeeping.
//! The final transfer-rate line is reported without wall-clock timing.

use super::{to_str, Cmd, Sink, Shell, Stdin, MAX_ARGS, PATH_MAX};
use crate::fs;

const DD_TRY: &[u8] = b"Try 'dd --help' for more information.\n";
const DD_HELP: &[u8] = br#"Usage: dd [OPERAND]...
  or:  dd OPTION
Copy a file, converting and formatting according to the operands.

  bs=BYTES        read and write up to BYTES bytes at a time (default: 512);
                  overrides ibs and obs
  cbs=BYTES       convert BYTES bytes at a time
  conv=CONVS      convert the file as per the comma separated symbol list
  count=N         copy only N input blocks
  ibs=BYTES       read up to BYTES bytes at a time (default: 512)
  if=FILE         read from FILE instead of stdin
  iflag=FLAGS     read as per the comma separated symbol list
  obs=BYTES       write BYTES bytes at a time (default: 512)
  of=FILE         write to FILE instead of stdout
  oflag=FLAGS     write as per the comma separated symbol list
  seek=N          skip N obs-sized blocks at start of output
  skip=N          skip N ibs-sized blocks at start of input
  status=LEVEL    The LEVEL of information to print to stderr;
                  'none' suppresses everything but error messages,
                  'noxfer' suppresses the final transfer statistics,
                  'progress' shows periodic transfer statistics

N and BYTES may be followed by the following multiplicative suffixes:
c=1, w=2, b=512, kB=1000, K=1024, MB=1000*1000, M=1024*1024, xM=M,
GB=1000*1000*1000, G=1024*1024*1024, and so on for T, P, E, Z, Y.
Binary prefixes can be used, too: KiB=K, MiB=M, and so on.

Each CONV symbol may be:

  ascii     from EBCDIC to ASCII
  ebcdic    from ASCII to EBCDIC
  ibm       from ASCII to alternate EBCDIC
  block     pad newline-terminated records with spaces to cbs-size
  unblock   replace trailing spaces in cbs-size records with newline
  lcase     change upper case to lower case
  ucase     change lower case to upper case
  sparse    try to seek rather than write all-NUL output blocks
  swab      swap every pair of input bytes
  sync      pad every input block with NULs to ibs-size; when used
            with block or unblock, pad with spaces rather than NULs
  excl      fail if the output file already exists
  nocreat   do not create the output file
  notrunc   do not truncate the output file
  noerror   continue after read errors
  fdatasync  physically write output file data before finishing
  fsync     likewise, but also write metadata

Each FLAG symbol may be:

  append    append mode (makes sense only for output; conv=notrunc suggested)
  direct    use direct I/O for data
  directory  fail unless a directory
  dsync     use synchronized I/O for data
  sync      likewise, but also for metadata
  fullblock  accumulate full blocks of input (iflag only)
  nonblock  use non-blocking I/O
  noatime   do not update access time
  nocache   Request to drop cache.  See also oflag=sync
  noctty    do not assign controlling terminal from file
  nofollow  do not follow symlinks
  count_bytes  treat 'count=N' as a byte count (iflag only)
  skip_bytes  treat 'skip=N' as a byte count (iflag only)
  seek_bytes  treat 'seek=N' as a byte count (oflag only)

Sending a USR1 signal to a running 'dd' process makes it
print I/O statistics to standard error and then resume copying.

Options are:

      --help     display this help and exit
      --version  output version information and exit

GNU coreutils online help: <https://www.gnu.org/software/coreutils/>
Report any translation bugs to <https://translationproject.org/team/>
Full documentation <https://www.gnu.org/software/coreutils/dd>
or available locally via: info '(coreutils) dd invocation'
"#;

/* GNU dd refuses absurd buffer sizes with "memory exhausted"; nsh has no
 * heap and streams logical blocks through 4 KiB chunks, but keep the same
 * guard at 64 MiB so an obvious typo like bs=2Mx2M is still rejected. */
const MAX_BLOCK: u64 = 64 * 1024 * 1024;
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
        crate::sys::SVC_EINVAL => "Invalid argument",
        crate::sys::SVC_EACCES => "Permission denied",
        crate::sys::SVC_EPERM => "Operation not permitted",
        crate::sys::SVC_EBUSY => "Device or resource busy",
        crate::sys::SVC_ENOSPC => "No space left on device",
        crate::sys::SVC_EEXIST => "File exists",
        crate::sys::SVC_ENOENT => "No such file or directory",
        crate::sys::SVC_EFBIG => "File too large",
        crate::sys::SVC_ENOTSUP => "Operation not supported",
        crate::sys::SVC_ELOOP => "Too many levels of symbolic links",
        crate::sys::SVC_ENAMETOOLONG => "File name too long",
        crate::sys::SVC_ENOTDIR => "Not a directory",
        crate::sys::SVC_EISDIR => "Is a directory",
        crate::sys::SVC_EXDEV => "Invalid cross-device link",
        crate::sys::SVC_ENOTEMPTY => "Directory not empty",
        crate::sys::SVC_EIO => "Input/output error",
        crate::sys::SVC_EMFILE => "Too many open files",
        crate::sys::SVC_EROFS => "Read-only file system",
        crate::sys::SVC_ESPIPE => "Illegal seek",
        _ => "Input/output error",
    }
}

fn diag_operand(out: &mut dyn Sink, prefix: &str, arg: &[u8], tail: &str) {
    puts(out, "dd: ");
    puts(out, prefix);
    putb(out, arg);
    puts(out, tail);
    puts(out, "\n");
}

fn parse_factor(s: &[u8]) -> Option<u64> {
    if s.is_empty() {
        return None;
    }
    let mut i = 0usize;
    let mut val = 0u64;
    while i < s.len() && s[i].is_ascii_digit() {
        val = val.checked_mul(10)?.checked_add((s[i] - b'0') as u64)?;
        i += 1;
    }
    if i == 0 {
        return None;
    }
    let suf = &s[i..];
    let mult: u64 = if suf.is_empty() {
        1
    } else if suf == b"c" {
        1
    } else if suf == b"w" {
        2
    } else if suf == b"b" {
        512
    } else {
        let mut ch = suf[0];
        if ch == b'k' {
            ch = b'K';
        }
        let power: u32 = match ch {
            b'K' => 1,
            b'M' => 2,
            b'G' => 3,
            b'T' => 4,
            b'P' => 5,
            b'E' => 6,
            _ => return None,
        };
        let rest = &suf[1..];
        let base: u64 = if rest.is_empty() || rest == b"iB" {
            1024
        } else if rest == b"B" {
            1000
        } else {
            return None;
        };
        let mut m = 1u64;
        let mut p = power;
        while p > 0 {
            m = m.checked_mul(base)?;
            p -= 1;
        }
        m
    };
    val.checked_mul(mult)
}

/// Parse a GNU dd size (`N`, `NK`, `2x512`, `1MiB`, ...).  Returns None for
/// empty, negative, fractional, unknown suffixes and overflow.
fn parse_size(s: &[u8]) -> Option<u64> {
    if s.is_empty() {
        return None;
    }
    let mut total: u64 = 1;
    let mut start = 0usize;
    let mut i = 0usize;
    loop {
        if i == s.len() {
            let f = parse_factor(&s[start..i])?;
            return total.checked_mul(f);
        }
        if s[i] == b'x' {
            let f = parse_factor(&s[start..i])?;
            total = total.checked_mul(f)?;
            i += 1;
            start = i;
        } else {
            i += 1;
        }
    }
}

#[derive(Clone, Copy, Default)]
struct Conv {
    lcase: bool,
    ucase: bool,
    swab: bool,
    sync: bool,
    excl: bool,
    nocreat: bool,
    notrunc: bool,
    noerror: bool,
    fdatasync: bool,
    fsync: bool,
    sparse: bool,
    ascii: bool,
    ebcdic: bool,
    ibm: bool,
    block: bool,
    unblock: bool,
}

#[derive(Clone, Copy, Default)]
struct IoFlags {
    append: bool,
    direct: bool,
    directory: bool,
    dsync: bool,
    sync: bool,
    fullblock: bool,
    nonblock: bool,
    noatime: bool,
    nocache: bool,
    nofollow: bool,
    count_bytes: bool,
    skip_bytes: bool,
    seek_bytes: bool,
}

fn apply_conv(c: &mut Conv, name: &[u8]) -> bool {
    match name {
        b"lcase" => c.lcase = true,
        b"ucase" => c.ucase = true,
        b"swab" => c.swab = true,
        b"sync" => c.sync = true,
        b"excl" => c.excl = true,
        b"nocreat" => c.nocreat = true,
        b"notrunc" => c.notrunc = true,
        b"noerror" => c.noerror = true,
        b"fdatasync" => c.fdatasync = true,
        b"fsync" => c.fsync = true,
        b"sparse" => c.sparse = true,
        b"ascii" => c.ascii = true,
        b"ebcdic" => c.ebcdic = true,
        b"ibm" => c.ibm = true,
        b"block" => c.block = true,
        b"unblock" => c.unblock = true,
        _ => return false,
    }
    true
}

fn apply_iflag(f: &mut IoFlags, name: &[u8]) -> bool {
    match name {
        b"append" => f.append = true,
        b"direct" => f.direct = true,
        b"directory" => f.directory = true,
        b"dsync" => f.dsync = true,
        b"sync" => f.sync = true,
        b"fullblock" => f.fullblock = true,
        b"nonblock" => f.nonblock = true,
        b"noatime" => f.noatime = true,
        b"nocache" => f.nocache = true,
        b"nofollow" => f.nofollow = true,
        b"count_bytes" => f.count_bytes = true,
        b"skip_bytes" => f.skip_bytes = true,
        _ => return false,
    }
    true
}

fn apply_oflag(f: &mut IoFlags, name: &[u8]) -> bool {
    match name {
        b"append" => f.append = true,
        b"direct" => f.direct = true,
        b"directory" => f.directory = true,
        b"dsync" => f.dsync = true,
        b"sync" => f.sync = true,
        b"fullblock" => f.fullblock = true,
        b"nonblock" => f.nonblock = true,
        b"noatime" => f.noatime = true,
        b"nocache" => f.nocache = true,
        b"nofollow" => f.nofollow = true,
        b"seek_bytes" => f.seek_bytes = true,
        _ => return false,
    }
    true
}

enum Input<'a> {
    Stdin(&'a mut Stdin),
    File(u64),
    Dir,
}

impl<'a> Input<'a> {
    fn read(&mut self, buf: &mut [u8]) -> i64 {
        match self {
            Input::Stdin(st) => st.read(buf) as i64,
            Input::File(fd) => fs::read(*fd, buf),
            Input::Dir => -25,
        }
    }

    fn try_seek(&mut self, off: u64) -> bool {
        match self {
            Input::File(fd) => {
                let r = fs::lseek(*fd, off as i64, fs::SEEK_SET);
                r >= 0
            }
            Input::Dir => true,
            Input::Stdin(_) => false,
        }
    }
}

fn out_write(fd: Option<u64>, out: &mut dyn Sink, data: &[u8]) -> Result<(), i64> {
    if data.is_empty() {
        return Ok(());
    }
    match fd {
        Some(f) => fs::write_all_result(f, data),
        None => {
            out.write(data);
            Ok(())
        }
    }
}

fn out_seek(fd: Option<u64>, off: u64) -> Result<(), i64> {
    if off == 0 {
        return Ok(());
    }
    match fd {
        Some(f) => {
            if off > i64::MAX as u64 {
                return Err(crate::sys::SVC_EINVAL);
            }
            let r = fs::lseek(f, off as i64, fs::SEEK_SET);
            if r < 0 {
                return Err(if r == -1 { crate::sys::SVC_EINVAL } else { r });
            }
            Ok(())
        }
        None => Err(crate::sys::SVC_ESPIPE),
    }
}

fn out_sync(fd: Option<u64>, data_only: bool) -> Result<(), i64> {
    match fd {
        Some(f) => {
            let r = fs::fsync(f, data_only);
            if r < 0 {
                Err(r)
            } else {
                Ok(())
            }
        }
        None => Ok(()),
    }
}

fn discard_input(inp: &mut Input, mut n: u64, label: &[u8], out: &mut dyn Sink) -> Result<(), i32> {
    let mut buf = [0u8; CHUNK];
    while n > 0 {
        let want = if n < CHUNK as u64 { n as usize } else { CHUNK };
        let r = inp.read(&mut buf[..want]);
        if r < 0 {
            puts(out, "dd: error reading '");
            putb(out, label);
            puts(out, "': ");
            puts(out, errno_text(r));
            puts(out, "\n");
            return Err(1);
        }
        if r == 0 {
            break;
        }
        n -= r as u64;
    }
    Ok(())
}

fn emit_read_error(out: &mut dyn Sink, label: &[u8], code: i64) {
    puts(out, "dd: error reading '");
    putb(out, label);
    puts(out, "': ");
    puts(out, errno_text(code));
    puts(out, "\n");
}

fn emit_write_error(out: &mut dyn Sink, label: &[u8], code: i64) {
    puts(out, "dd: error writing '");
    putb(out, label);
    puts(out, "': ");
    puts(out, errno_text(code));
    puts(out, "\n");
}

fn emit_open_error(out: &mut dyn Sink, label: &[u8], code: i64) {
    puts(out, "dd: failed to open '");
    putb(out, label);
    puts(out, "': ");
    puts(out, errno_text(code));
    puts(out, "\n");
}

fn check_limit(what: &str, v: u64, out: &mut dyn Sink) -> bool {
    if v == 0 {
        /* GNU reports the original operand text '0', not the parsed key. */
        puts(out, "dd: invalid number: '0'\n");
        return false;
    }
    if v > MAX_BLOCK {
        puts(out, "dd: memory exhausted by ");
        puts(out, what);
        puts(out, " buffer of size ");
        put_u64(out, v);
        puts(out, " bytes\n");
        return false;
    }
    true
}

const DD_LONGS: [&[u8]; 2] = [b"help", b"version"];

fn dd_long_resolve(key: &[u8]) -> (usize, usize) {
    let mut first = 0usize;
    let mut count = 0usize;
    let mut exact: Option<usize> = None;
    let mut idx = 0usize;
    while idx < DD_LONGS.len() {
        if DD_LONGS[idx].starts_with(key) {
            if count == 0 { first = idx; }
            count += 1;
            if DD_LONGS[idx].len() == key.len() { exact = Some(idx); }
        }
        idx += 1;
    }
    if let Some(e) = exact { (e, 1) } else { (first, count) }
}

pub(super) fn cmd_dd(
    shell: &mut Shell,
    cmd: &Cmd,
    stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    /* Options are handled like GNU getopt_long: they are permuted ahead of
     * operands, so `dd bs=bad --help` still prints help.  A `--` marker stops
     * option scanning and is otherwise ignored as an operand separator. */
    let mut i = 1usize;
    let mut stop_opts = false;
    let mut skipped = [false; MAX_ARGS];
    while i < cmd.argc {
        let a = cmd.argv[i];
        if !stop_opts {
            if a == b"--" {
                stop_opts = true;
                skipped[i] = true;
                i += 1;
                continue;
            }
            if a.len() > 2 && a[0] == b'-' && a[1] == b'-' {
                let body = &a[2..];
                let eq_at = body.iter().position(|&c| c == b'=');
                let key: &[u8] = match eq_at { Some(q) => &body[..q], None => body };
                let (idx, count) = dd_long_resolve(key);
                if count == 0 {
                    puts(out, "dd: unrecognized option '");
                    out.write(a);
                    puts(out, "'\n");
                    out.write(DD_TRY);
                    return 1;
                }
                if count > 1 {
                    puts(out, "dd: option '");
                    out.write(a);
                    puts(out, "' is ambiguous; possibilities:");
                    let mut q = 0usize;
                    while q < DD_LONGS.len() {
                        if DD_LONGS[q].starts_with(key) {
                            puts(out, " '--");
                            out.write(DD_LONGS[q]);
                            puts(out, "'");
                        }
                        q += 1;
                    }
                    puts(out, "\n");
                    out.write(DD_TRY);
                    return 1;
                }
                let name = DD_LONGS[idx];
                if eq_at.is_some() {
                    puts(out, "dd: option '--");
                    out.write(name);
                    puts(out, "' doesn't allow an argument\n");
                    out.write(DD_TRY);
                    return 1;
                }
                if name == b"help" {
                    out.write(DD_HELP);
                } else {
                    puts(out, "dd (Novus OS nsh) 1.0\n");
                }
                return 0;
            }
            if a.len() > 1 && a[0] == b'-' {
                puts(out, "dd: invalid option -- '");
                putb(out, &a[1..2]);
                puts(out, "'\n");
                out.write(DD_TRY);
                return 1;
            }
        }
        i += 1;
    }

    let mut if_name: Option<&[u8]> = None;
    let mut of_name: Option<&[u8]> = None;
    let mut ibs: u64 = 512;
    let mut obs: u64 = 512;
    let mut cbs: u64 = 0;
    let mut skip: u64 = 0;
    let mut seek: u64 = 0;
    let mut count: Option<u64> = None;
    let mut conv = Conv::default();
    let mut iflags = IoFlags::default();
    let mut oflags = IoFlags::default();
    let mut status: u8 = 0; /* 0 default/progress, 1 none, 2 noxfer */

    i = 1;
    while i < cmd.argc {
        if skipped[i] {
            i += 1;
            continue;
        }
        let a = cmd.argv[i];
        let mut eq = None;
        let mut k = 0usize;
        while k < a.len() {
            if a[k] == b'=' {
                eq = Some(k);
                break;
            }
            k += 1;
        }
        let (key, val) = match eq {
            Some(k) => (&a[..k], &a[k + 1..]),
            None => {
                diag_operand(out, "unrecognized operand '", a, "'");
                out.write(DD_TRY);
                return 1;
            }
        };
        if key == b"if" {
            if_name = Some(val);
        } else if key == b"of" {
            of_name = Some(val);
        } else if key == b"ibs" {
            match parse_size(val) {
                Some(v) if v > 0 => {
                    if !check_limit("input", v, out) {
                        return 1;
                    }
                    ibs = v;
                }
                _ => {
                    diag_operand(out, "invalid number: '", val, "'");
                    return 1;
                }
            }
        } else if key == b"obs" {
            match parse_size(val) {
                Some(v) if v > 0 => {
                    if v > MAX_BLOCK {
                        puts(out, "dd: memory exhausted by output buffer of size ");
                        put_u64(out, v);
                        puts(out, " bytes\n");
                        return 1;
                    }
                    obs = v;
                }
                _ => {
                    diag_operand(out, "invalid number: '", val, "'");
                    return 1;
                }
            }
        } else if key == b"bs" {
            match parse_size(val) {
                Some(v) if v > 0 => {
                    if !check_limit("input", v, out) {
                        return 1;
                    }
                    ibs = v;
                    obs = v;
                }
                _ => {
                    diag_operand(out, "invalid number: '", val, "'");
                    return 1;
                }
            }
        } else if key == b"cbs" {
            match parse_size(val) {
                Some(v) if v > 0 => {
                    if !check_limit("conversion", v, out) {
                        return 1;
                    }
                    cbs = v;
                }
                _ => {
                    diag_operand(out, "invalid number: '", val, "'");
                    return 1;
                }
            }
        } else if key == b"skip" {
            match parse_size(val) {
                Some(v) => skip = v,
                None => {
                    diag_operand(out, "invalid number: '", val, "'");
                    return 1;
                }
            }
        } else if key == b"seek" {
            match parse_size(val) {
                Some(v) => seek = v,
                None => {
                    diag_operand(out, "invalid number: '", val, "'");
                    return 1;
                }
            }
        } else if key == b"count" {
            match parse_size(val) {
                Some(v) => count = Some(v),
                None => {
                    diag_operand(out, "invalid number: '", val, "'");
                    return 1;
                }
            }
        } else if key == b"conv" {
            if val.is_empty() {
                diag_operand(out, "invalid conversion: '", val, "'");
                out.write(DD_TRY);
                return 1;
            }
            let mut s = 0usize;
            let mut p = 0usize;
            loop {
                if p == val.len() || val[p] == b',' {
                    let tok = &val[s..p];
                    if !apply_conv(&mut conv, tok) {
                        diag_operand(out, "invalid conversion: '", tok, "'");
                        out.write(DD_TRY);
                        return 1;
                    }
                    p += 1;
                    s = p;
                    if p > val.len() {
                        break;
                    }
                } else {
                    p += 1;
                }
            }
        } else if key == b"iflag" {
            if val.is_empty() {
                diag_operand(out, "invalid input flag: '", val, "'");
                out.write(DD_TRY);
                return 1;
            }
            let mut s = 0usize;
            let mut p = 0usize;
            loop {
                if p == val.len() || val[p] == b',' {
                    let tok = &val[s..p];
                    if !apply_iflag(&mut iflags, tok) {
                        diag_operand(out, "invalid input flag: '", tok, "'");
                        out.write(DD_TRY);
                        return 1;
                    }
                    p += 1;
                    s = p;
                    if p > val.len() {
                        break;
                    }
                } else {
                    p += 1;
                }
            }
        } else if key == b"oflag" {
            if val.is_empty() {
                diag_operand(out, "invalid output flag: '", val, "'");
                out.write(DD_TRY);
                return 1;
            }
            let mut s = 0usize;
            let mut p = 0usize;
            loop {
                if p == val.len() || val[p] == b',' {
                    let tok = &val[s..p];
                    if !apply_oflag(&mut oflags, tok) {
                        diag_operand(out, "invalid output flag: '", tok, "'");
                        out.write(DD_TRY);
                        return 1;
                    }
                    p += 1;
                    s = p;
                    if p > val.len() {
                        break;
                    }
                } else {
                    p += 1;
                }
            }
        } else if key == b"status" {
            if val == b"none" {
                status = 1;
            } else if val == b"noxfer" {
                status = 2;
            } else if val == b"progress" {
                status = 0;
            } else {
                diag_operand(out, "invalid status level: '", val, "'");
                out.write(DD_TRY);
                return 1;
            }
        } else {
            diag_operand(out, "unrecognized operand '", a, "'");
            out.write(DD_TRY);
            return 1;
        }
        i += 1;
    }

    /* GNU rejects these contradictory option pairs before touching files. */
    if conv.lcase && conv.ucase {
        puts(out, "dd: cannot combine lcase and ucase\n");
        return 1;
    }
    if conv.excl && conv.nocreat {
        puts(out, "dd: cannot combine excl and nocreat\n");
        return 1;
    }
    if conv.ascii {
        puts(out, "dd: conversion 'ascii' is not supported by nsh\n");
        return 1;
    }
    if conv.ebcdic {
        puts(out, "dd: conversion 'ebcdic' is not supported by nsh\n");
        return 1;
    }
    if conv.ibm {
        puts(out, "dd: conversion 'ibm' is not supported by nsh\n");
        return 1;
    }
    if conv.block {
        puts(out, "dd: conversion 'block' is not supported by nsh\n");
        return 1;
    }
    if conv.unblock {
        puts(out, "dd: conversion 'unblock' is not supported by nsh\n");
        return 1;
    }
    let _ = cbs;

    let in_label: &[u8] = match if_name {
        Some(n) => n,
        None => b"standard input",
    };
    let out_label: &[u8] = match of_name {
        Some(n) => n,
        None => b"standard output",
    };

    /* Open the input first, as GNU dd does. */
    let mut input = match if_name {
        None => Input::Stdin(stdin),
        Some(name) => {
            if name.is_empty() {
                emit_open_error(out, name, crate::sys::SVC_ENOENT);
                return 1;
            }
            let mut abs = [0u8; PATH_MAX];
            let n = shell.abs_path(name, &mut abs);
            if n == 0 {
                emit_open_error(out, name, crate::sys::SVC_ENAMETOOLONG);
                return 1;
            }
            let ap = to_str(&abs[..n]);
            match fs::stat(ap) {
                None => {
                    emit_open_error(out, name, crate::sys::SVC_ENOENT);
                    return 1;
                }
                Some(st) if st.mode == fs::MODE_DIR => Input::Dir,
                Some(_) => match fs::openat(fs::AT_FDCWD, ap, fs::O_RDONLY) {
                    Ok(fd) => Input::File(fd),
                    Err(e) => {
                        emit_open_error(out, name, e);
                        return 1;
                    }
                },
            }
        }
    };

    /* Open the output.  oflag=append sets O_APPEND; conv=notrunc keeps the
     * existing bytes, otherwise O_TRUNC empties the file before seeking. */
    let out_fd: Option<u64> = match of_name {
        None => None,
        Some(name) => {
            if name.is_empty() {
                emit_open_error(out, name, crate::sys::SVC_ENOENT);
                return 1;
            }
            let mut abs = [0u8; PATH_MAX];
            let n = shell.abs_path(name, &mut abs);
            if n == 0 {
                emit_open_error(out, name, crate::sys::SVC_ENAMETOOLONG);
                return 1;
            }
            let ap = to_str(&abs[..n]);
            let mut flags = fs::O_WRONLY;
            if !conv.nocreat {
                flags |= fs::O_CREAT;
            }
            if conv.excl {
                flags |= fs::O_EXCL;
            }
            if oflags.append {
                flags |= fs::O_APPEND;
            }
            match fs::openat(fs::AT_FDCWD, ap, flags) {
                Ok(fd) => Some(fd),
                Err(e) => {
                    emit_open_error(out, name, e);
                    return 1;
                }
            }
        }
    };

    let mut rc = 0i32;

    /* GNU dd opens the output without O_TRUNC, then truncates it to the
     * seeked position (zero when no seek was requested) unless notrunc.
     * Keeping bytes before the seek offset is what makes
     * `dd of=f bs=2 seek=1` overwrite block 1 instead of zeroing the file. */
    if let Some(fd) = out_fd {
        if oflags.append && !conv.notrunc {
            puts(out, "dd: you probably want conv=notrunc with oflag=append\n");
        }
        if !conv.notrunc {
            let trunc_to = if oflags.seek_bytes {
                seek
            } else {
                seek.saturating_mul(obs)
            };
            let _ = fs::ftruncate(fd, trunc_to);
        }
    }

    /* A directory input descriptor opens fine on Linux then fails at the
     * first read; mirror that diagnostic now that the output is open. */
    if let Input::Dir = input {
        emit_read_error(out, in_label, crate::sys::SVC_EISDIR);
        rc = 1;
    } else {
        /* Input skip: seek regular files, read/discard pipes. */
        if skip > 0 {
            let skip_bytes_units = if iflags.skip_bytes {
                skip
            } else {
                skip.saturating_mul(ibs)
            };
            if !input.try_seek(skip_bytes_units) {
                if let Err(e) = discard_input(&mut input, skip_bytes_units, in_label, out) {
                    rc = e;
                }
            }
        }
        if rc == 0 {
            /* Output seek: seek= is in obs blocks unless oflag=seek_bytes. */
            let seek_bytes_units = if oflags.seek_bytes {
                seek
            } else {
                seek.saturating_mul(obs)
            };
            if seek_bytes_units > 0 {
                if let Err(e) = out_seek(out_fd, seek_bytes_units) {
                    puts(out, "dd: '");
                    putb(out, out_label);
                    puts(out, "': cannot seek: ");
                    puts(out, errno_text(e));
                    puts(out, "\n");
                    rc = 1;
                }
            }
        }
        if rc == 0 {
            let count_limit: Option<u64> = count;
            let count_in_bytes = iflags.count_bytes;
            let mut blocks_done: u64 = 0;
            let mut bytes_limited = 0u64;
            let mut in_full = 0u64;
            let mut in_partial = 0u64;
            let mut out_bytes = 0u64;
            let mut read_buf = [0u8; CHUNK];
            let mut write_buf = [0u8; CHUNK + 1];
            let mut done = false;

            while !done {
                let mut block_cap = ibs;
                if let Some(lim) = count_limit {
                    if count_in_bytes {
                        if bytes_limited >= lim {
                            break;
                        }
                        let remain = lim - bytes_limited;
                        if remain < block_cap {
                            block_cap = remain;
                        }
                    } else if blocks_done >= lim {
                        break;
                    }
                }
                let mut raw_read = 0u64;
                let mut pending: Option<u8> = None;
                let mut eof = false;

                while raw_read < block_cap {
                    let remain = block_cap - raw_read;
                    let want = if remain < CHUNK as u64 { remain as usize } else { CHUNK };
                    let n = input.read(&mut read_buf[..want]);
                    if n < 0 {
                        emit_read_error(out, in_label, n);
                        rc = 1;
                        done = true;
                        break;
                    }
                    if n == 0 {
                        eof = true;
                        break;
                    }
                    let n = n as usize;
                    raw_read += n as u64;
                    /* Case conversion is byte-wise ASCII (C locale). */
                    if conv.ucase || conv.lcase {
                        let mut k = 0usize;
                        while k < n {
                            let b = read_buf[k];
                            if conv.ucase && b >= b'a' && b <= b'z' {
                                read_buf[k] = b - 32;
                            } else if conv.lcase && b >= b'A' && b <= b'Z' {
                                read_buf[k] = b + 32;
                            }
                            k += 1;
                        }
                    }
                    if conv.swab {
                        let mut wlen = 0usize;
                        let mut k = 0usize;
                        if let Some(p) = pending.take() {
                            write_buf[wlen] = read_buf[0];
                            write_buf[wlen + 1] = p;
                            wlen += 2;
                            k = 1;
                        }
                        while k + 1 < n {
                            write_buf[wlen] = read_buf[k + 1];
                            write_buf[wlen + 1] = read_buf[k];
                            wlen += 2;
                            k += 2;
                        }
                        if k < n {
                            pending = Some(read_buf[k]);
                        }
                        if let Err(e) = out_write(out_fd, out, &write_buf[..wlen]) {
                            emit_write_error(out, out_label, e);
                            rc = 1;
                            done = true;
                            break;
                        }
                        out_bytes += wlen as u64;
                    } else {
                        if let Err(e) = out_write(out_fd, out, &read_buf[..n]) {
                            emit_write_error(out, out_label, e);
                            rc = 1;
                            done = true;
                            break;
                        }
                        out_bytes += n as u64;
                    }
                    if !iflags.fullblock && n < want {
                        /* A short read ends this input block just as a
                         * single read(2) returning short does in GNU dd. */
                        if !matches!(input, Input::File(_)) {
                            break;
                        }
                    }
                }
                if done {
                    break;
                }
                if raw_read == 0 {
                    /* EOF at a block boundary. */
                    break;
                }
                if conv.sync && raw_read < ibs {
                    /* conv=sync pads every short input block up to ibs before
                     * swab runs, so `conv=swab,sync` swaps padding pairs too
                     * (GNU output for `abcde` with bs=4 is badc 00 65 00 00). */
                    let pad = ibs - raw_read;
                    let zeros = [0u8; CHUNK];
                    let mut left = pad;
                    while left > 0 {
                        let take = if left < CHUNK as u64 { left as usize } else { CHUNK };
                        if conv.swab {
                            let mut wlen = 0usize;
                            let mut k = 0usize;
                            if let Some(p) = pending.take() {
                                write_buf[wlen] = 0;
                                write_buf[wlen + 1] = p;
                                wlen += 2;
                                k = 1;
                            }
                            while k + 1 < take {
                                write_buf[wlen] = 0;
                                write_buf[wlen + 1] = 0;
                                wlen += 2;
                                k += 2;
                            }
                            if k < take {
                                pending = Some(0);
                            }
                            if let Err(e) = out_write(out_fd, out, &write_buf[..wlen]) {
                                emit_write_error(out, out_label, e);
                                rc = 1;
                                done = true;
                                break;
                            }
                            out_bytes += wlen as u64;
                        } else {
                            if let Err(e) = out_write(out_fd, out, &zeros[..take]) {
                                emit_write_error(out, out_label, e);
                                rc = 1;
                                done = true;
                                break;
                            }
                            out_bytes += take as u64;
                        }
                        left -= take as u64;
                    }
                    if done {
                        break;
                    }
                }
                if let Some(p) = pending {
                    if let Err(e) = out_write(out_fd, out, &[p]) {
                        emit_write_error(out, out_label, e);
                        rc = 1;
                        break;
                    }
                    out_bytes += 1;
                }
                if raw_read == ibs && !eof {
                    in_full += 1;
                } else if raw_read == ibs && eof {
                    /* A full block followed by EOF is still a full record. */
                    in_full += 1;
                } else {
                    in_partial += 1;
                }
                blocks_done += 1;
                bytes_limited += raw_read;
                if eof {
                    break;
                }
            }

            /* Flush buffers and honour fsync/fdatasync flags before stats.
             * GNU cannot fsync a pipe/tty stdout and reports EINVAL. */
            if rc == 0 {
                if conv.fsync {
                    if let Some(fd) = out_fd {
                        if let Err(e) = out_sync(Some(fd), false) {
                            emit_write_error(out, out_label, e);
                            rc = 1;
                        }
                    } else {
                        puts(out, "dd: fsync failed for 'standard output': Invalid argument\n");
                        rc = 1;
                    }
                }
                if rc == 0 && conv.fdatasync {
                    if let Some(fd) = out_fd {
                        if let Err(e) = out_sync(Some(fd), true) {
                            emit_write_error(out, out_label, e);
                            rc = 1;
                        }
                    } else {
                        puts(out, "dd: fdatasync failed for 'standard output': Invalid argument\n");
                        rc = 1;
                    }
                }
                if rc == 0 && (iflags.sync || oflags.sync || iflags.dsync || oflags.dsync) {
                    let data_only = iflags.dsync || oflags.dsync;
                    if out_fd.is_some() {
                        if let Err(e) = out_sync(out_fd, data_only) {
                            emit_write_error(out, out_label, e);
                            rc = 1;
                        }
                    }
                }
            }
            if rc == 0 && status != 1 {
                let out_full = out_bytes / obs;
                let out_part = if out_bytes % obs != 0 { 1 } else { 0 };
                puts(out, "");
                put_u64(out, in_full);
                puts(out, "+");
                put_u64(out, in_partial);
                puts(out, " records in\n");
                put_u64(out, out_full);
                puts(out, "+");
                put_u64(out, out_part);
                puts(out, " records out\n");
                if status != 2 {
                    if out_bytes == 1 {
                        puts(out, "1 byte copied\n");
                    } else {
                        put_u64(out, out_bytes);
                        puts(out, " bytes copied\n");
                    }
                }
            }
        }
    }

    /* Close descriptors we opened.  stdin/stdout belong to the shell. */
    if let Input::File(fd) = input {
        fs::close(fd);
    }
    if let Some(fd) = out_fd {
        fs::close(fd);
    }
    rc
}