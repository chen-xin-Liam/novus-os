//! BusyBox-style applets for `nsh`.
//!
//! Each function here has the builtin signature `fn(&mut Shell, &Cmd, &mut
//! Stdin, &mut dyn Sink) -> i32` and is registered in `cmds::BUILTINS`. The
//! set mirrors the applets BusyBox ships that make sense on this system:
//! text filters (`seq sort uniq cut tr tee rev nl printf base64 hexdump
//! sha256sum cmp`), file helpers (`basename dirname du`), and system probes
//! (`uname hostname id uptime free sleep kill reboot poweroff`).
//!
//! Conventions follow the rest of the shell: arguments come from `cmd.argv`,
//! standard input is a [`Stdin`], output is a [`Sink`], and a failure prints
//! `name: message` and returns a non-zero exit code. There is no heap, so
//! every buffer is a fixed-size stack array and oversized input is reported
//! rather than silently truncated.

use super::{to_str, Cmd, PATH_MAX, Shell, Sink, Stdin};
use crate::fs;
use crate::sinfo;
use crate::sys;

/* ---- output helpers ---------------------------------------------------- */

fn puts(out: &mut dyn Sink, s: &str) {
    out.write(s.as_bytes());
}

fn putb(out: &mut dyn Sink, b: &[u8]) {
    out.write(b);
}

fn putc(out: &mut dyn Sink, c: u8) {
    out.write(&[c]);
}

fn put_dec(out: &mut dyn Sink, mut v: u64) {
    if v == 0 {
        putc(out, b'0');
        return;
    }
    let mut tmp = [0u8; 20];
    let mut n = 0;
    while v > 0 && n < 20 {
        tmp[n] = b'0' + (v % 10) as u8;
        v /= 10;
        n += 1;
    }
    while n > 0 {
        n -= 1;
        putc(out, tmp[n]);
    }
}

fn put_i64(out: &mut dyn Sink, v: i64) {
    if v < 0 {
        putc(out, b'-');
        put_dec(out, v.unsigned_abs());
    } else {
        put_dec(out, v as u64);
    }
}

fn put_hex(out: &mut dyn Sink, v: u64, width: usize) {
    const HEX: &[u8; 16] = b"0123456789abcdef";
    let mut i = width;
    while i > 0 {
        i -= 1;
        putc(out, HEX[((v >> (4 * i)) & 0xF) as usize]);
    }
}

fn name_err(out: &mut dyn Sink, cmd: &str, arg: &[u8], msg: &str) {
    puts(out, cmd);
    puts(out, ": ");
    putb(out, arg);
    puts(out, ": ");
    puts(out, msg);
    putc(out, b'\n');
}

/* ---- input helpers ----------------------------------------------------- */

const IO_BUF: usize = 4096;

/// Read all of standard input into `buf`; returns the number of bytes read.
fn read_stdin(stdin: &mut Stdin, buf: &mut [u8]) -> usize {
    let mut n = 0;
    while n < buf.len() {
        let r = stdin.read(&mut buf[n..]);
        if r == 0 {
            break;
        }
        n += r;
    }
    n
}

/// Read a whole file into `buf`. Returns `None` when the file cannot be
/// opened; a file larger than `buf` is truncated to the buffer (the caller
/// reports that when it matters).
fn read_file(shell: &mut Shell, arg: &[u8], buf: &mut [u8]) -> Option<usize> {
    let mut abs = [0u8; PATH_MAX];
    let n = shell.abs_path(arg, &mut abs);
    if n == 0 {
        return None;
    }
    let fd = fs::open(to_str(&abs[..n]), false)?;
    let mut total = 0;
    while total < buf.len() {
        let r = fs::read(fd, &mut buf[total..]);
        if r <= 0 {
            break;
        }
        total += r as usize;
    }
    fs::close(fd);
    Some(total)
}

/// Slice `data` into lines, returning `(start, len)` pairs. A trailing
/// newline does not produce an empty final line.
fn split_lines(data: &[u8], out: &mut [(usize, usize)]) -> usize {
    let mut n = 0;
    let mut start = 0;
    let mut i = 0;
    while i < data.len() {
        if data[i] == b'\n' && n < out.len() {
            let mut end = i;
            if end > start && data[end - 1] == b'\r' {
                end -= 1;
            }
            out[n] = (start, end - start);
            n += 1;
            start = i + 1;
        }
        i += 1;
    }
    if start < data.len() && n < out.len() {
        let mut end = data.len();
        if end > start && data[end - 1] == b'\r' {
            end -= 1;
        }
        out[n] = (start, end - start);
        n += 1;
    }
    n
}

fn parse_i64(s: &[u8]) -> Option<i64> {
    let s = core::str::from_utf8(s).ok()?.trim();
    s.parse::<i64>().ok()
}

/* ---- text applets ------------------------------------------------------ */

/// `seq [-s SEP] [first [incr]] last`
pub fn cmd_seq(_shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut sep: &[u8] = b"\n";
    let mut nums: [i64; 3] = [0; 3];
    let mut nnum = 0;
    let mut k = 1;
    while k < cmd.argc {
        let a = cmd.argv[k];
        if a == b"-s" && k + 1 < cmd.argc {
            sep = cmd.argv[k + 1];
            k += 2;
            continue;
        }
        if a == b"--" {
            k += 1;
            continue;
        }
        if nnum < 3 {
            match parse_i64(a) {
                Some(v) => {
                    nums[nnum] = v;
                    nnum += 1;
                }
                None => {
                    name_err(out, "seq", a, "invalid number");
                    return 1;
                }
            }
        }
        k += 1;
    }
    let (first, incr, last) = match nnum {
        1 => (1, 1, nums[0]),
        2 => (nums[0], 1, nums[1]),
        3 => (nums[0], nums[1], nums[2]),
        _ => {
            puts(out, "seq: missing operand\n");
            return 1;
        }
    };
    if incr == 0 {
        puts(out, "seq: increment must not be zero\n");
        return 1;
    }
    let mut v = first;
    let mut first_out = true;
    let mut guard = 0u64;
    while guard < 1_000_000 {
        if (incr > 0 && v > last) || (incr < 0 && v < last) {
            break;
        }
        if !first_out {
            putb(out, sep);
        }
        first_out = false;
        put_i64(out, v);
        v += incr;
        guard += 1;
    }
    if !first_out {
        putc(out, b'\n');
    }
    0
}

/// `sort [-r] [-n] [-u] [FILE...]`
pub fn cmd_sort(shell: &mut Shell, cmd: &Cmd, stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut rev = false;
    let mut num = false;
    let mut uniq = false;
    let mut files: [&[u8]; 8] = [&[]; 8];
    let mut nfiles = 0;
    let mut k = 1;
    while k < cmd.argc {
        let a = cmd.argv[k];
        if a == b"--" {
            k += 1;
            while k < cmd.argc && nfiles < 8 {
                files[nfiles] = cmd.argv[k];
                nfiles += 1;
                k += 1;
            }
            break;
        }
        if a.len() > 1 && a[0] == b'-' {
            for &f in &a[1..] {
                match f {
                    b'r' => rev = true,
                    b'n' => num = true,
                    b'u' => uniq = true,
                    _ => {
                        puts(out, "sort: invalid option -- '");
                        putc(out, f);
                        puts(out, "'\n");
                        return 2;
                    }
                }
            }
        } else if nfiles < 8 {
            files[nfiles] = a;
            nfiles += 1;
        }
        k += 1;
    }

    let mut buf = [0u8; IO_BUF];
    let len;
    if nfiles == 0 {
        len = read_stdin(stdin, &mut buf);
    } else {
        let mut total = 0;
        for f in files[..nfiles].iter() {
            match read_file(shell, f, &mut buf[total..]) {
                Some(n) => total += n,
                None => {
                    name_err(out, "sort", f, "cannot open");
                    return 1;
                }
            }
        }
        len = total;
    }

    let mut lines = [(0usize, 0usize); 256];
    let n = split_lines(&buf[..len], &mut lines);
    let lines = &mut lines[..n];

    // Insertion sort keeps the order stable for equal keys.
    for i in 1..lines.len() {
        let key = lines[i];
        let mut j = i;
        while j > 0 {
            let a = &buf[lines[j - 1].0..lines[j - 1].0 + lines[j - 1].1];
            let b = &buf[key.0..key.0 + key.1];
            let less = if num {
                let av = parse_i64(a).unwrap_or(0);
                let bv = parse_i64(b).unwrap_or(0);
                if rev { av > bv } else { av < bv }
            } else if rev {
                a > b
            } else {
                a < b
            };
            if !less {
                break;
            }
            lines[j] = lines[j - 1];
            j -= 1;
        }
        lines[j] = key;
    }

    let mut prev: Option<(usize, usize)> = None;
    for &(s, l) in lines.iter() {
        let cur = &buf[s..s + l];
        if uniq {
            if let Some((ps, pl)) = prev {
                if &buf[ps..ps + pl] == cur {
                    continue;
                }
            }
        }
        putb(out, cur);
        putc(out, b'\n');
        prev = Some((s, l));
    }
    0
}

/// `uniq [-c] [-d] [-u] [FILE]`
pub fn cmd_uniq(shell: &mut Shell, cmd: &Cmd, stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut count = false;
    let mut only_dup = false;
    let mut only_uniq = false;
    let mut file: Option<&[u8]> = None;
    for k in 1..cmd.argc {
        let a = cmd.argv[k];
        if a == b"-c" {
            count = true;
        } else if a == b"-d" {
            only_dup = true;
        } else if a == b"-u" {
            only_uniq = true;
        } else if file.is_none() {
            file = Some(a);
        } else {
            puts(out, "uniq: too many operands\n");
            return 2;
        }
    }
    let mut buf = [0u8; IO_BUF];
    let len = match file {
        Some(f) => match read_file(shell, f, &mut buf) {
            Some(n) => n,
            None => {
                name_err(out, "uniq", f, "cannot open");
                return 1;
            }
        },
        None => read_stdin(stdin, &mut buf),
    };
    let mut lines = [(0usize, 0usize); 256];
    let n = split_lines(&buf[..len], &mut lines);
    let lines = &lines[..n];

    let mut i = 0;
    while i < lines.len() {
        let (s, l) = lines[i];
        let cur = &buf[s..s + l];
        let mut j = i + 1;
        while j < lines.len() {
            let (s2, l2) = lines[j];
            if &buf[s2..s2 + l2] != cur {
                break;
            }
            j += 1;
        }
        let cnt = j - i;
        let dup = cnt > 1;
        let show = if only_dup {
            dup
        } else if only_uniq {
            !dup
        } else {
            true
        };
        if show {
            if count {
                let mut tmp = [0u8; 20];
                let mut v = cnt as u64;
                let mut t = 0;
                if v == 0 {
                    tmp[t] = b'0';
                    t += 1;
                }
                while v > 0 {
                    tmp[t] = b'0' + (v % 10) as u8;
                    v /= 10;
                    t += 1;
                }
                while t > 0 {
                    t -= 1;
                    putc(out, tmp[t]);
                }
                putc(out, b' ');
            }
            putb(out, cur);
            putc(out, b'\n');
        }
        i = j;
    }
    0
}

/// `cut -d DELIM -f LIST | -c LIST [FILE...]`
pub fn cmd_cut(shell: &mut Shell, cmd: &Cmd, stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut delim: Option<u8> = None;
    let mut fields: Option<&[u8]> = None;
    let mut chars: Option<&[u8]> = None;
    let mut file: Option<&[u8]> = None;
    let mut k = 1;
    while k < cmd.argc {
        let a = cmd.argv[k];
        if a == b"-d" && k + 1 < cmd.argc {
            delim = Some(cmd.argv[k + 1].first().copied().unwrap_or(b'\t'));
            k += 2;
            continue;
        }
        if a == b"-f" && k + 1 < cmd.argc {
            fields = Some(cmd.argv[k + 1]);
            k += 2;
            continue;
        }
        if a == b"-c" && k + 1 < cmd.argc {
            chars = Some(cmd.argv[k + 1]);
            k += 2;
            continue;
        }
        if a == b"--" {
            k += 1;
            if k < cmd.argc {
                file = Some(cmd.argv[k]);
                k += 1;
            }
            continue;
        }
        if a.len() > 1 && a[0] == b'-' {
            puts(out, "cut: unsupported option: ");
            putb(out, a);
            putc(out, b'\n');
            return 2;
        }
        if file.is_none() {
            file = Some(a);
        }
        k += 1;
    }
    if fields.is_none() && chars.is_none() {
        puts(out, "cut: you must specify a list of bytes, characters, or fields\n");
        return 2;
    }
    let mut buf = [0u8; IO_BUF];
    let len = match file {
        Some(f) => match read_file(shell, f, &mut buf) {
            Some(n) => n,
            None => {
                name_err(out, "cut", f, "cannot open");
                return 1;
            }
        },
        None => read_stdin(stdin, &mut buf),
    };
    let mut lines = [(0usize, 0usize); 256];
    let n = split_lines(&buf[..len], &mut lines);
    for &(s, l) in lines[..n].iter() {
        let line = &buf[s..s + l];
        if let Some(list) = chars {
            for (i, &b) in line.iter().enumerate() {
                if list_has(list, i as u64 + 1) {
                    putc(out, b);
                }
            }
            putc(out, b'\n');
        } else if let Some(list) = fields {
            let d = delim.unwrap_or(b'\t');
            let mut fi = 1u64;
            let mut start = 0usize;
            let mut first = true;
            let mut i = 0;
            loop {
                let end = if i < line.len() && line[i] != d { i + 1 } else { i };
                if i == line.len() || line[i] == d {
                    if list_has(list, fi) {
                        if !first {
                            putc(out, d);
                        }
                        putb(out, &line[start..end]);
                        first = false;
                    }
                    fi += 1;
                    start = i + 1;
                    if i == line.len() {
                        break;
                    }
                }
                i += 1;
            }
            putc(out, b'\n');
        }
    }
    0
}

/// Is `v` in a `cut`-style list such as `1,3-5`?
fn list_has(list: &[u8], v: u64) -> bool {
    let mut i = 0;
    while i < list.len() {
        let mut lo = 0u64;
        let mut hi = 0u64;
        while i < list.len() && list[i] >= b'0' && list[i] <= b'9' {
            lo = lo * 10 + (list[i] - b'0') as u64;
            i += 1;
        }
        if i < list.len() && list[i] == b'-' {
            i += 1;
            while i < list.len() && list[i] >= b'0' && list[i] <= b'9' {
                hi = hi * 10 + (list[i] - b'0') as u64;
                i += 1;
            }
        } else {
            hi = lo;
        }
        if v >= lo && v <= hi {
            return true;
        }
        if i < list.len() {
            i += 1;
        }
    }
    false
}

/// `tr [-d] SET1 [SET2]`
pub fn cmd_tr(_shell: &mut Shell, cmd: &Cmd, stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut del = false;
    let mut set1: Option<&[u8]> = None;
    let mut set2: Option<&[u8]> = None;
    let mut k = 1;
    while k < cmd.argc {
        let a = cmd.argv[k];
        if a == b"-d" {
            del = true;
        } else if set1.is_none() {
            set1 = Some(a);
        } else if set2.is_none() {
            set2 = Some(a);
        }
        k += 1;
    }
    let Some(set1) = set1 else {
        puts(out, "tr: missing operand\n");
        return 1;
    };
    let mut buf = [0u8; IO_BUF];
    let len = read_stdin(stdin, &mut buf);
    let mut i = 0;
    while i < len {
        let c = buf[i];
        i += 1;
        if del {
            if set_contains(set1, c) {
                continue;
            }
            putc(out, c);
            continue;
        }
        match set2 {
            Some(s2) => {
                if let Some(pos) = set_index(set1, c) {
                    putc(out, set_at(s2, pos).unwrap_or(c));
                } else {
                    putc(out, c);
                }
            }
            None => putc(out, c),
        }
    }
    0
}

/// Expand a `tr` set (ranges like `a-z` and backslash escapes) into `out`.
fn tr_expand(src: &[u8], out: &mut [u8]) -> usize {
    let mut n = 0;
    let mut i = 0;
    while i < src.len() && n < out.len() {
        let mut c = src[i];
        if c == b'\\' && i + 1 < src.len() {
            i += 1;
            c = match src[i] {
                b'n' => b'\n',
                b't' => b'\t',
                b'r' => b'\r',
                other => other,
            };
        }
        if i + 2 < src.len() && src[i + 1] == b'-' {
            let end = src[i + 2];
            let mut v = c;
            while v <= end && n < out.len() {
                out[n] = v;
                n += 1;
                if v == 255 {
                    break;
                }
                v += 1;
            }
            i += 3;
            continue;
        }
        out[n] = c;
        n += 1;
        i += 1;
    }
    n
}

fn set_contains(set: &[u8], c: u8) -> bool {
    let mut tmp = [0u8; 256];
    let n = tr_expand(set, &mut tmp);
    tmp[..n].contains(&c)
}

fn set_index(set: &[u8], c: u8) -> Option<usize> {
    let mut tmp = [0u8; 256];
    let n = tr_expand(set, &mut tmp);
    tmp[..n].iter().position(|&b| b == c)
}

fn set_at(set: &[u8], idx: usize) -> Option<u8> {
    let mut tmp = [0u8; 256];
    let n = tr_expand(set, &mut tmp);
    if n == 0 {
        None
    } else {
        Some(tmp[idx.min(n - 1)])
    }
}

/// `tee [-a] FILE...`
pub fn cmd_tee(shell: &mut Shell, cmd: &Cmd, stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut append = false;
    let mut files: [&[u8]; 8] = [&[]; 8];
    let mut nfiles = 0;
    for k in 1..cmd.argc {
        let a = cmd.argv[k];
        if a == b"-a" {
            append = true;
        } else if nfiles < 8 {
            files[nfiles] = a;
            nfiles += 1;
        }
    }
    let mut fds = [0u64; 8];
    let mut nopen = 0;
    let mut status = 0;
    for f in files[..nfiles].iter() {
        let mut abs = [0u8; PATH_MAX];
        let n = shell.abs_path(f, &mut abs);
        let mut flags = fs::O_WRONLY | fs::O_CREAT;
        if append {
            flags |= fs::O_APPEND;
        } else {
            flags |= fs::O_TRUNC;
        }
        match fs::openat(fs::AT_FDCWD, to_str(&abs[..n]), flags) {
            Ok(fd) => {
                fds[nopen] = fd;
                nopen += 1;
            }
            Err(_) => {
                name_err(out, "tee", f, "cannot open");
                status = 1;
            }
        }
    }
    let mut buf = [0u8; 1024];
    loop {
        let r = stdin.read(&mut buf);
        if r == 0 {
            break;
        }
        out.write(&buf[..r]);
        for fd in fds[..nopen].iter() {
            if fs::write(*fd, &buf[..r]) <= 0 {
                status = 1;
            }
        }
    }
    for fd in fds[..nopen].iter() {
        fs::close(*fd);
    }
    status
}

/// `rev` - reverse the characters of each line.
pub fn cmd_rev(_shell: &mut Shell, _cmd: &Cmd, stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut buf = [0u8; IO_BUF];
    let len = read_stdin(stdin, &mut buf);
    let mut lines = [(0usize, 0usize); 256];
    let n = split_lines(&buf[..len], &mut lines);
    for &(s, l) in lines[..n].iter() {
        let mut i = l;
        while i > 0 {
            i -= 1;
            putc(out, buf[s + i]);
        }
        putc(out, b'\n');
    }
    0
}

/// `nl` - number lines.
pub fn cmd_nl(_shell: &mut Shell, _cmd: &Cmd, stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut buf = [0u8; IO_BUF];
    let len = read_stdin(stdin, &mut buf);
    let mut lines = [(0usize, 0usize); 256];
    let n = split_lines(&buf[..len], &mut lines);
    for (idx, &(s, l)) in lines[..n].iter().enumerate() {
        let num = idx as u64 + 1;
        let mut w = 6usize;
        let mut t = num;
        while t >= 10 {
            t /= 10;
            if w > 1 {
                w -= 1;
            }
        }
        let mut pad = w;
        while pad > 0 {
            putc(out, b' ');
            pad -= 1;
        }
        put_dec(out, num);
        putc(out, b'\t');
        putb(out, &buf[s..s + l]);
        putc(out, b'\n');
    }
    0
}

/// `printf FORMAT [ARG...]`
pub fn cmd_printf(_shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    if cmd.argc < 2 {
        puts(out, "printf: missing format\n");
        return 1;
    }
    let fmt = cmd.argv[1];
    let mut argi = 2usize;
    let mut i = 0;
    while i < fmt.len() {
        let c = fmt[i];
        if c == b'\\' && i + 1 < fmt.len() {
            i += 1;
            match fmt[i] {
                b'n' => putc(out, b'\n'),
                b't' => putc(out, b'\t'),
                b'r' => putc(out, b'\r'),
                b'\\' => putc(out, b'\\'),
                b'0' => putc(out, 0),
                other => putc(out, other),
            }
            i += 1;
            continue;
        }
        if c != b'%' {
            putc(out, c);
            i += 1;
            continue;
        }
        i += 1;
        if i >= fmt.len() {
            break;
        }
        // Skip width/precision modifiers such as %08x or %5d.
        let mut width = 0usize;
        while i < fmt.len() && fmt[i] >= b'0' && fmt[i] <= b'9' {
            width = width * 10 + (fmt[i] - b'0') as usize;
            i += 1;
        }
        if i >= fmt.len() {
            break;
        }
        let spec = fmt[i];
        i += 1;
        if spec == b'%' {
            putc(out, b'%');
            continue;
        }
        let arg = if argi < cmd.argc {
            let a = cmd.argv[argi];
            argi += 1;
            a
        } else {
            b""
        };
        match spec {
            b's' => putb(out, arg),
            b'c' => putc(out, arg.first().copied().unwrap_or(0)),
            b'd' | b'i' => {
                let v = parse_i64(arg).unwrap_or(0);
                let mut digits = 0usize;
                let mut t = v.unsigned_abs();
                loop {
                    digits += 1;
                    t /= 10;
                    if t == 0 {
                        break;
                    }
                }
                let mut pad = width.saturating_sub(digits + usize::from(v < 0));
                while pad > 0 {
                    putc(out, b' ');
                    pad -= 1;
                }
                put_i64(out, v);
            }
            b'u' => {
                let v = parse_i64(arg).unwrap_or(0).unsigned_abs();
                put_dec(out, v);
            }
            b'x' => {
                let v = parse_i64(arg).unwrap_or(0).unsigned_abs();
                let mut digits = 1usize;
                let mut t = v;
                while t >= 16 {
                    t /= 16;
                    digits += 1;
                }
                let mut pad = width.saturating_sub(digits);
                while pad > 0 {
                    putc(out, b'0');
                    pad -= 1;
                }
                put_hex(out, v, digits);
            }
            _ => {
                putc(out, b'%');
                putc(out, spec);
            }
        }
    }
    0
}

/// `base64 [-d] [FILE]`
pub fn cmd_base64(shell: &mut Shell, cmd: &Cmd, stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut decode = false;
    let mut file: Option<&[u8]> = None;
    for k in 1..cmd.argc {
        let a = cmd.argv[k];
        if a == b"-d" {
            decode = true;
        } else if file.is_none() {
            file = Some(a);
        }
    }
    let mut buf = [0u8; IO_BUF];
    let len = match file {
        Some(f) => match read_file(shell, f, &mut buf) {
            Some(n) => n,
            None => {
                name_err(out, "base64", f, "cannot open");
                return 1;
            }
        },
        None => read_stdin(stdin, &mut buf),
    };
    if !decode {
        const T: &[u8; 64] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        let mut i = 0;
        while i + 2 < len {
            let v = ((buf[i] as u32) << 16) | ((buf[i + 1] as u32) << 8) | buf[i + 2] as u32;
            putc(out, T[((v >> 18) & 0x3F) as usize]);
            putc(out, T[((v >> 12) & 0x3F) as usize]);
            putc(out, T[((v >> 6) & 0x3F) as usize]);
            putc(out, T[(v & 0x3F) as usize]);
            i += 3;
        }
        let rem = len - i;
        if rem == 1 {
            let v = (buf[i] as u32) << 16;
            putc(out, T[((v >> 18) & 0x3F) as usize]);
            putc(out, T[((v >> 12) & 0x3F) as usize]);
            puts(out, "==");
        } else if rem == 2 {
            let v = ((buf[i] as u32) << 16) | ((buf[i + 1] as u32) << 8);
            putc(out, T[((v >> 18) & 0x3F) as usize]);
            putc(out, T[((v >> 12) & 0x3F) as usize]);
            putc(out, T[((v >> 6) & 0x3F) as usize]);
            putc(out, b'=');
        }
        if len > 0 {
            putc(out, b'\n');
        }
        return 0;
    }
    // decode
    let mut acc = 0u32;
    let mut bits = 0u32;
    for &c in buf[..len].iter() {
        let v = match c {
            b'A'..=b'Z' => (c - b'A') as u32,
            b'a'..=b'z' => (c - b'a') as u32 + 26,
            b'0'..=b'9' => (c - b'0') as u32 + 52,
            b'+' => 62,
            b'/' => 63,
            b'=' => break,
            b'\n' | b'\r' | b' ' | b'\t' => continue,
            _ => {
                puts(out, "base64: invalid input\n");
                return 1;
            }
        };
        acc = (acc << 6) | v;
        bits += 6;
        if bits >= 8 {
            bits -= 8;
            putc(out, ((acc >> bits) & 0xFF) as u8);
        }
    }
    0
}

/// `hexdump [-C] [-n N] [FILE]`
pub fn cmd_hexdump(shell: &mut Shell, cmd: &Cmd, stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut canonical = false;
    let mut limit: Option<usize> = None;
    let mut file: Option<&[u8]> = None;
    let mut k = 1;
    while k < cmd.argc {
        let a = cmd.argv[k];
        if a == b"-C" {
            canonical = true;
        } else if a == b"-n" && k + 1 < cmd.argc {
            limit = parse_i64(cmd.argv[k + 1]).map(|v| v.max(0) as usize);
            k += 2;
            continue;
        } else if file.is_none() {
            file = Some(a);
        }
        k += 1;
    }
    let mut buf = [0u8; IO_BUF];
    let mut len = match file {
        Some(f) => match read_file(shell, f, &mut buf) {
            Some(n) => n,
            None => {
                name_err(out, "hexdump", f, "cannot open");
                return 1;
            }
        },
        None => read_stdin(stdin, &mut buf),
    };
    if let Some(l) = limit {
        if l < len {
            len = l;
        }
    }
    let mut off = 0usize;
    while off < len {
        let chunk = core::cmp::min(16, len - off);
        if canonical {
            put_hex(out, off as u64, 8);
            putc(out, b' ');
            for i in 0..16 {
                if i < chunk {
                    putc(out, b' ');
                    put_hex(out, buf[off + i] as u64, 2);
                } else {
                    puts(out, "   ");
                }
                if i == 7 {
                    putc(out, b' ');
                }
            }
            puts(out, "  |");
            for i in 0..chunk {
                let c = buf[off + i];
                putc(out, if c >= 0x20 && c < 0x7F { c } else { b'.' });
            }
            puts(out, "|\n");
        } else {
            put_hex(out, off as u64, 7);
            for i in 0..chunk {
                putc(out, b' ');
                put_hex(out, buf[off + i] as u64, 2);
            }
            putc(out, b'\n');
        }
        off += chunk;
    }
    put_hex(out, len as u64, 8);
    putc(out, b'\n');
    0
}

/// `sha256sum FILE...`
pub fn cmd_sha256sum(shell: &mut Shell, cmd: &Cmd, stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut buf = [0u8; IO_BUF];
    if cmd.argc < 2 {
        let len = read_stdin(stdin, &mut buf);
        let d = super::crypto::sha256::sha256(&buf[..len]);
        for &b in d.iter() {
            put_hex(out, b as u64, 2);
        }
        puts(out, "  -\n");
        return 0;
    }
    let mut status = 0;
    for k in 1..cmd.argc {
        let f = cmd.argv[k];
        match read_file(shell, f, &mut buf) {
            Some(len) => {
                let d = super::crypto::sha256::sha256(&buf[..len]);
                for &b in d.iter() {
                    put_hex(out, b as u64, 2);
                }
                puts(out, "  ");
                putb(out, f);
                putc(out, b'\n');
            }
            None => {
                name_err(out, "sha256sum", f, "cannot open");
                status = 1;
            }
        }
    }
    status
}

/// `cmp FILE1 FILE2`
pub fn cmd_cmp(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    if cmd.argc < 3 {
        puts(out, "cmp: missing operand\n");
        return 2;
    }
    let mut a = [0u8; IO_BUF];
    let mut b = [0u8; IO_BUF];
    let na = match read_file(shell, cmd.argv[1], &mut a) {
        Some(n) => n,
        None => {
            name_err(out, "cmp", cmd.argv[1], "cannot open");
            return 2;
        }
    };
    let nb = match read_file(shell, cmd.argv[2], &mut b) {
        Some(n) => n,
        None => {
            name_err(out, "cmp", cmd.argv[2], "cannot open");
            return 2;
        }
    };
    let n = core::cmp::min(na, nb);
    for i in 0..n {
        if a[i] != b[i] {
            puts(out, "differ: byte ");
            put_dec(out, i as u64 + 1);
            puts(out, ", line ");
            // Count newlines before the difference for a line number.
            let mut line = 1u64;
            for &c in a[..i].iter() {
                if c == b'\n' {
                    line += 1;
                }
            }
            put_dec(out, line);
            putc(out, b'\n');
            return 1;
        }
    }
    if na != nb {
        puts(out, "differ: size ");
        put_dec(out, na as u64);
        puts(out, " vs ");
        put_dec(out, nb as u64);
        putc(out, b'\n');
        return 1;
    }
    0
}

/* ---- file helpers ------------------------------------------------------ */

/// `basename PATH`
pub fn cmd_basename(_shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    if cmd.argc < 2 {
        puts(out, "basename: missing operand\n");
        return 1;
    }
    let mut p = cmd.argv[1];
    while p.len() > 1 && p[p.len() - 1] == b'/' {
        p = &p[..p.len() - 1];
    }
    let name = match p.iter().rposition(|&c| c == b'/') {
        Some(i) => &p[i + 1..],
        None => p,
    };
    putb(out, name);
    putc(out, b'\n');
    0
}

/// `dirname PATH`
pub fn cmd_dirname(_shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    if cmd.argc < 2 {
        puts(out, "dirname: missing operand\n");
        return 1;
    }
    let mut p = cmd.argv[1];
    while p.len() > 1 && p[p.len() - 1] == b'/' {
        p = &p[..p.len() - 1];
    }
    match p.iter().rposition(|&c| c == b'/') {
        None => puts(out, ".\n"),
        Some(0) => puts(out, "/\n"),
        Some(i) => {
            putb(out, &p[..i]);
            putc(out, b'\n');
        }
    }
    0
}

/// `du [-s] [-h] [PATH]` - total bytes under a path.
pub fn cmd_du(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut summary = false;
    let mut human = false;
    let mut path: Option<&[u8]> = None;
    for k in 1..cmd.argc {
        let a = cmd.argv[k];
        if a == b"-s" {
            summary = true;
        } else if a == b"-h" {
            human = true;
        } else if path.is_none() {
            path = Some(a);
        }
    }
    let target = path.unwrap_or(b".");
    let mut abs = [0u8; PATH_MAX];
    let n = shell.abs_path(target, &mut abs);
    if n == 0 {
        puts(out, "du: path too long\n");
        return 1;
    }
    let ap = to_str(&abs[..n]);
    let mut total = 0u64;
    match fs::stat(ap) {
        Some(st) if st.mode == fs::MODE_DIR => {
            du_walk(ap, 0, &mut total, out, summary, human);
        }
        Some(st) => {
            total = st.size;
            if !summary {
                du_print(out, total, ap, human);
            }
        }
        None => {
            puts(out, "du: ");
            putb(out, target);
            puts(out, ": no such file or directory\n");
            return 1;
        }
    }
    if summary {
        du_print(out, total, ap, human);
    }
    0
}

fn du_print(out: &mut dyn Sink, bytes: u64, path: &str, human: bool) {
    if human {
        if bytes >= 1024 * 1024 {
            put_dec(out, bytes / (1024 * 1024));
            putc(out, b'M');
        } else if bytes >= 1024 {
            put_dec(out, bytes / 1024);
            putc(out, b'K');
        } else {
            put_dec(out, bytes);
            putc(out, b'B');
        }
    } else {
        put_dec(out, bytes);
    }
    putc(out, b'\t');
    puts(out, path);
    putc(out, b'\n');
}

fn du_walk(path: &str, depth: usize, total: &mut u64, out: &mut dyn Sink, summary: bool,
           human: bool) {
    if depth > 8 {
        return;
    }
    let Some(fd) = fs::opendir(path) else {
        return;
    };
    let mut entries: [(u16, [u8; 64], usize); 64] = [(0, [0; 64], 0); 64];
    let mut n = 0;
    while let Some(Some(e)) = fs::readdir(fd) {
        let nm = e.name().as_bytes();
        if nm == b"." || nm == b".." {
            continue;
        }
        if n < entries.len() {
            let mut copy = [0u8; 64];
            let l = core::cmp::min(nm.len(), copy.len());
            copy[..l].copy_from_slice(&nm[..l]);
            entries[n] = (e.mode, copy, l);
            n += 1;
        }
    }
    fs::close(fd);
    for &(mode, ref name, nlen) in entries[..n].iter() {
        let mut child = [0u8; PATH_MAX];
        let mut cl = 0;
        for &b in path.as_bytes() {
            if cl < PATH_MAX - 1 {
                child[cl] = b;
                cl += 1;
            }
        }
        if cl == 0 || child[cl - 1] != b'/' {
            if cl < PATH_MAX - 1 {
                child[cl] = b'/';
                cl += 1;
            }
        }
        for &b in &name[..nlen] {
            if cl < PATH_MAX - 1 {
                child[cl] = b;
                cl += 1;
            }
        }
        let cp = to_str(&child[..cl]);
        if mode == fs::MODE_DIR {
            du_walk(cp, depth + 1, total, out, summary, human);
        } else {
            let size = fs::stat(cp).map(|s| s.size).unwrap_or(0);
            *total += size;
            if !summary {
                du_print(out, size, cp, human);
            }
        }
    }
}

/* ---- system applets ---------------------------------------------------- */

/// `uname [-a] [-s] [-r] [-m] [-n] [-o]`
pub fn cmd_uname(_shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut all = false;
    let mut show = [false; 6]; // s r m n o
    for k in 1..cmd.argc {
        let a = cmd.argv[k];
        if a == b"-a" {
            all = true;
        } else if a == b"-s" {
            show[0] = true;
        } else if a == b"-r" {
            show[1] = true;
        } else if a == b"-m" {
            show[2] = true;
        } else if a == b"-n" {
            show[3] = true;
        } else if a == b"-o" {
            show[4] = true;
        } else if a.len() > 1 && a[0] == b'-' {
            for &f in &a[1..] {
                match f {
                    b'a' => all = true,
                    b's' => show[0] = true,
                    b'r' => show[1] = true,
                    b'm' => show[2] = true,
                    b'n' => show[3] = true,
                    b'o' => show[4] = true,
                    _ => {
                        puts(out, "uname: invalid option -- '");
                        putc(out, f);
                        puts(out, "'\n");
                        return 2;
                    }
                }
            }
        }
    }
    if all {
        show = [true; 6];
    }
    if !show.iter().any(|&b| b) {
        show[0] = true;
    }
    let mut first = true;
    let fields: [&str; 5] = [
        "Novus",
        env!("NOVUS_VERSION"),
        "x86_64",
        "novus",
        "Novus OS",
    ];
    for (i, &v) in fields.iter().enumerate() {
        if show[i] {
            if !first {
                putc(out, b' ');
            }
            first = false;
            puts(out, v);
        }
    }
    putc(out, b'\n');
    0
}

/// `hostname`
pub fn cmd_hostname(_shell: &mut Shell, _cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    puts(out, "novus\n");
    0
}

/// `id`
pub fn cmd_id(_shell: &mut Shell, _cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    puts(out, "uid=1000(user) gid=1000(user) groups=1000(user)\n");
    0
}

fn sysinfo_port(shell: &Shell) -> u64 {
    if shell.sys_port != 0 {
        shell.sys_port
    } else {
        crate::ipc::lookup(sinfo::PORT_NAME).unwrap_or(0)
    }
}

/// Bounded snapshots also work in a pipeline or on a serial console without
/// job control. Match tasks by PID, since the order can change between pages.
pub fn cmd_top(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    if cmd.argc == 2 && cmd.argv[1] == b"--help" {
        super::cmds::help_print_topic(cmd.argv[0], out);
        return 0;
    }
    let count = match &cmd.argv[1..cmd.argc] {
        [] => Some(3),
        [flag, value] if *flag == b"-n" => parse_i64(value),
        _ => None,
    };
    let Some(count @ 1..=60) = count else {
        puts(out, "usage: top [-n 1..60]\n");
        return 2;
    };
    let port = sysinfo_port(shell);
    // Match taskman's paged sysinfo limit. PROCESS_MAX only covers the
    // separate process_list syscall, which can return fewer rows.
    let mut previous = [(0u32, 0u32); 64];
    let mut last_count = 0;
    let mut last_tick = 0;
    for sample in 0..count {
        if sample > 0 && sys::sleep_ticks(100) < 0 {
            puts(out, "top: sleep failed\n");
            return 1;
        }
        let Some(stats) = sinfo::stats(port) else {
            puts(out, "top: sysinfo unavailable\n");
            return 1;
        };
        let elapsed = stats.uptime.saturating_sub(last_tick);
        puts(out, "Free KiB: ");
        put_dec(out, stats.free_kb);
        puts(out, "  Tasks: ");
        put_dec(out, stats.tasks as u64);
        puts(out, "\nPID  CPU%  CPUticks  KiB  DiskKiB  RxKiB  TxKiB  Name\n");
        let mut current = [(0u32, 0u32); 64];
        let mut used = 0;
        loop {
            let Some(page) = sinfo::tasks2(port, used as u16) else {
                puts(out, "top: task list unavailable\n");
                return 1;
            };
            if page.n as usize > page.rec.len() || (page.n == 0 && used < page.total as usize) {
                puts(out, "top: incomplete task list\n");
                return 1;
            }
            for task in &page.rec[..page.n as usize] {
                if used == current.len() {
                    puts(out, "top: task list exceeds process limit\n");
                    return 1;
                }
                put_dec(out, task.pid as u64);
                puts(out, "  ");
                let prior = previous[..last_count].iter().find(|old| old.0 == task.pid);
                if let Some(old) = prior.filter(|_| elapsed > 0) {
                    let ticks = task.cpu_ticks.wrapping_sub(old.1) as u64;
                    put_dec(out, (ticks * 100 / elapsed).min(100));
                } else {
                    puts(out, "-");
                }
                for value in [task.cpu_ticks as u64, task.mem_pages as u64 * 4,
                              task.disk_kb as u64, task.net_rx_kb as u64, task.net_tx_kb as u64] {
                    puts(out, "  ");
                    put_dec(out, value);
                }
                puts(out, "  ");
                puts(out, task.name());
                putc(out, b'\n');
                current[used] = (task.pid, task.cpu_ticks);
                used += 1;
            }
            if used >= page.total as usize { break; }
        }
        previous = current;
        last_count = used;
        last_tick = stats.uptime;
    }
    0
}

fn print_ipv4(out: &mut dyn Sink, ip: u32) {
    for (index, octet) in ip.to_le_bytes().iter().enumerate() {
        if index != 0 { putc(out, b'.'); }
        put_dec(out, *octet as u64);
    }
}

/// The same read-only adapter snapshot as netman. Do not start a probe.
pub fn cmd_ifconfig(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    if cmd.argc == 2 && cmd.argv[1] == b"--help" {
        super::cmds::help_print_topic(cmd.argv[0], out);
        return 0;
    }
    if cmd.argc != 1 {
        puts(out, "usage: ifconfig (display only)\n");
        return 2;
    }
    let Some(net) = sinfo::net(sysinfo_port(shell)) else {
        puts(out, "ifconfig: sysinfo unavailable\n");
        return 1;
    };
    if net.ndev == 0 {
        puts(out, "ifconfig: no network adapter detected\n");
        return 1;
    }
    puts(out, net.model());
    puts(out, if net.link != 0 { " link up" } else { " link down" });
    if net.speed_mbps != 0 {
        putc(out, b' ');
        put_dec(out, net.speed_mbps as u64);
        puts(out, " Mbps");
    }
    puts(out, "\nIPv4 ");
    print_ipv4(out, net.ip);
    puts(out, "  mask ");
    print_ipv4(out, net.mask);
    puts(out, "  gateway ");
    print_ipv4(out, net.gw);
    puts(out, "\nRX packets ");
    put_dec(out, net.rx_pkts);
    puts(out, " errors ");
    put_dec(out, net.rx_err);
    puts(out, "\nTX packets ");
    put_dec(out, net.tx_pkts);
    puts(out, " errors ");
    put_dec(out, net.tx_err);
    putc(out, b'\n');
    0
}

/// netman and nsh share one kernel ICMP operation. Only the configured
/// gateway is supported, and an in-flight request must not be displaced.
pub fn cmd_ping(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    if cmd.argc == 2 && cmd.argv[1] == b"--help" {
        super::cmds::help_print_topic(b"ping", out);
        return 0;
    }
    if cmd.argc != 2 || cmd.argv[1] != b"gateway" {
        puts(out, "usage: ping gateway\n");
        return 2;
    }
    let port = sysinfo_port(shell);
    let Some(net) = sinfo::net(port) else {
        puts(out, "ping: sysinfo unavailable\n");
        return 1;
    };
    if net.gw == 0 || net.ip == 0 || net.link == 0 {
        puts(out, "ping: no active IPv4 gateway\n");
        return 1;
    }
    if matches!(net.ping_state, sinfo::PING_ARP | sinfo::PING_SENT) {
        puts(out, "ping: another request is in progress\n");
        return 1;
    }
    if sinfo::ping(port, net.gw) != Some(0) {
        puts(out, "ping: gateway request failed\n");
        return 1;
    }
    for _ in 0..50 {
        if sys::sleep_ticks(10) < 0 { break; }
        let Some(now) = sinfo::net(port) else { break };
        if now.gw != net.gw || now.ip != net.ip { break; }
        match now.ping_state {
            sinfo::PING_OK => {
                puts(out, "gateway reply: ");
                put_dec(out, now.rtt_ms as u64);
                puts(out, " ms\n");
                return 0;
            }
            sinfo::PING_ARP | sinfo::PING_SENT => continue,
            sinfo::PING_TIMEOUT => {
                puts(out, "ping: gateway timed out\n");
                return 1;
            }
            _ => break,
        }
    }
    puts(out, "ping: no result for the current gateway\n");
    1
}

fn np_u16(s: &[u8]) -> Option<u16> {
    if s.is_empty() || s.len() > 5 {
        return None;
    }
    let mut v: u32 = 0;
    for &c in s {
        if !c.is_ascii_digit() {
            return None;
        }
        v = v * 10 + (c - b'0') as u32;
        if v > 65535 {
            return None;
        }
    }
    Some(v as u16)
}

fn np_add(dst: &mut [u8; sys::NETPROTO_TX_MAX], n: &mut usize, b: &[u8]) -> bool {
    if *n + b.len() > dst.len() {
        return false;
    }
    dst[*n..*n + b.len()].copy_from_slice(b);
    *n += b.len();
    true
}

fn np_run(mode: u32, host: &[u8], port: u16, tx: &[u8], out: &mut dyn Sink) -> i32 {
    if host.is_empty() || host.len() >= sys::NETPROTO_HOST_MAX {
        puts(out, "netreq: host is empty or too long\n");
        return 2;
    }
    let mut req = sys::NetprotoReq::zeroed();
    req.mode = mode;
    req.port = port;
    req.timeout_ms = 5000;
    req.tx_len = tx.len() as u32;
    req.host[..host.len()].copy_from_slice(host);
    req.tx[..tx.len()].copy_from_slice(tx);
    let mut rx = [0u8; 4096];
    let rc = sys::netproto(&req, &mut rx);
    if rc < 0 {
        puts(out, "netreq: failed rc=");
        put_dec(out, (-rc) as u64);
        putc(out, b'\n');
        return 1;
    }
    let n = rc as usize;
    if n != 0 {
        out.write(&rx[..n]);
        if rx[n - 1] != b'\n' {
            putc(out, b'\n');
        }
    }
    0
}

/// Generic TCP/UDP request tool plus presets that build common plaintext and
/// binary application-protocol exchanges on top of SYS_NETPROTO.
pub fn cmd_netreq(_shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    if cmd.argc == 2 && (cmd.argv[1] == b"--help" || cmd.argv[1] == b"-h") {
        super::cmds::help_print_topic(b"netreq", out);
        return 0;
    }
    if cmd.argc < 2 {
        puts(out, "usage: netreq --help\n");
        return 2;
    }
    let sub = cmd.argv[1];
    let mut tx = [0u8; sys::NETPROTO_TX_MAX];
    let mut n = 0usize;
    if sub == b"tcp" || sub == b"udp" {
        if cmd.argc < 5 {
            puts(out, "usage: netreq tcp|udp HOST PORT TEXT...\n");
            return 2;
        }
        let Some(port) = np_u16(cmd.argv[3]) else {
            puts(out, "netreq: invalid port\n");
            return 2;
        };
        for i in 4..cmd.argc {
            if i != 4 && !np_add(&mut tx, &mut n, b" ") {
                puts(out, "netreq: payload too large\n");
                return 2;
            }
            if !np_add(&mut tx, &mut n, cmd.argv[i]) {
                puts(out, "netreq: payload too large\n");
                return 2;
            }
        }
        if sub == b"tcp" && !np_add(&mut tx, &mut n, b"\r\n") {
            puts(out, "netreq: payload too large\n");
            return 2;
        }
        let mode = if sub == b"tcp" { sys::NETPROTO_MODE_TCP } else { sys::NETPROTO_MODE_UDP };
        return np_run(mode, cmd.argv[2], port, &tx[..n], out);
    }
    if sub == b"http" && cmd.argc == 5 {
        let Some(port) = np_u16(cmd.argv[3]) else {
            puts(out, "netreq: invalid port\n");
            return 2;
        };
        let ok = np_add(&mut tx, &mut n, b"GET ")
            && np_add(&mut tx, &mut n, cmd.argv[4])
            && np_add(&mut tx, &mut n, b" HTTP/1.0\r\nHost: ")
            && np_add(&mut tx, &mut n, cmd.argv[2])
            && np_add(&mut tx, &mut n, b"\r\nConnection: close\r\n\r\n");
        if !ok {
            puts(out, "netreq: payload too large\n");
            return 2;
        }
        return np_run(sys::NETPROTO_MODE_TCP, cmd.argv[2], port, &tx[..n], out);
    }
    if sub == b"whois" && cmd.argc == 3 {
        let ok = np_add(&mut tx, &mut n, cmd.argv[2]) && np_add(&mut tx, &mut n, b"\r\n");
        if !ok {
            puts(out, "netreq: payload too large\n");
            return 2;
        }
        return np_run(sys::NETPROTO_MODE_TCP, b"whois.iana.org", 43, &tx[..n], out);
    }
    if sub == b"ftp" && cmd.argc == 5 {
        let ok = np_add(&mut tx, &mut n, b"USER ")
            && np_add(&mut tx, &mut n, cmd.argv[3])
            && np_add(&mut tx, &mut n, b"\r\nPASS ")
            && np_add(&mut tx, &mut n, cmd.argv[4])
            && np_add(&mut tx, &mut n, b"\r\nPWD\r\nQUIT\r\n");
        if !ok {
            puts(out, "netreq: payload too large\n");
            return 2;
        }
        return np_run(sys::NETPROTO_MODE_TCP, cmd.argv[2], 21, &tx[..n], out);
    }
    if sub == b"smtp" && cmd.argc == 7 {
        let ok = np_add(&mut tx, &mut n, b"EHLO novus\r\nMAIL FROM:<")
            && np_add(&mut tx, &mut n, cmd.argv[3])
            && np_add(&mut tx, &mut n, b">\r\nRCPT TO:<")
            && np_add(&mut tx, &mut n, cmd.argv[4])
            && np_add(&mut tx, &mut n, b">\r\nDATA\r\nSubject: ")
            && np_add(&mut tx, &mut n, cmd.argv[5])
            && np_add(&mut tx, &mut n, b"\r\n\r\n")
            && np_add(&mut tx, &mut n, cmd.argv[6])
            && np_add(&mut tx, &mut n, b"\r\n.\r\nQUIT\r\n");
        if !ok {
            puts(out, "netreq: payload too large\n");
            return 2;
        }
        return np_run(sys::NETPROTO_MODE_TCP, cmd.argv[2], 25, &tx[..n], out);
    }
    if sub == b"pop3" && cmd.argc == 5 {
        let ok = np_add(&mut tx, &mut n, b"USER ")
            && np_add(&mut tx, &mut n, cmd.argv[3])
            && np_add(&mut tx, &mut n, b"\r\nPASS ")
            && np_add(&mut tx, &mut n, cmd.argv[4])
            && np_add(&mut tx, &mut n, b"\r\nSTAT\r\nLIST\r\nQUIT\r\n");
        if !ok {
            puts(out, "netreq: payload too large\n");
            return 2;
        }
        return np_run(sys::NETPROTO_MODE_TCP, cmd.argv[2], 110, &tx[..n], out);
    }
    if sub == b"imap" && cmd.argc == 5 {
        let ok = np_add(&mut tx, &mut n, b"a1 LOGIN ")
            && np_add(&mut tx, &mut n, cmd.argv[3])
            && np_add(&mut tx, &mut n, b" ")
            && np_add(&mut tx, &mut n, cmd.argv[4])
            && np_add(&mut tx, &mut n, b"\r\na2 LIST \"\" \"*\"\r\na3 LOGOUT\r\n");
        if !ok {
            puts(out, "netreq: payload too large\n");
            return 2;
        }
        return np_run(sys::NETPROTO_MODE_TCP, cmd.argv[2], 143, &tx[..n], out);
    }
    if sub == b"mqtt" && cmd.argc == 5 {
        let topic = cmd.argv[3];
        let msg = cmd.argv[4];
        let rem = 2 + topic.len() + msg.len();
        if topic.is_empty() || topic.len() > 250 || rem > 400 {
            puts(out, "netreq: mqtt topic/message too large\n");
            return 2;
        }
        let connect: [u8; 14] = [
            0x10, 0x0c, 0x00, 0x04, b'M', b'Q', b'T', b'T', 0x04, 0x02, 0x00, 0x1e, 0x00, 0x00,
        ];
        let ok = np_add(&mut tx, &mut n, &connect)
            && np_add(&mut tx, &mut n, &[0x30, rem as u8, (topic.len() >> 8) as u8, topic.len() as u8])
            && np_add(&mut tx, &mut n, topic)
            && np_add(&mut tx, &mut n, msg)
            && np_add(&mut tx, &mut n, &[0xe0, 0x00]);
        if !ok {
            puts(out, "netreq: mqtt packet too large\n");
            return 2;
        }
        return np_run(sys::NETPROTO_MODE_TCP, cmd.argv[2], 1883, &tx[..n], out);
    }
    if sub == b"tftp" && cmd.argc == 4 {
        let file = cmd.argv[3];
        let ok = np_add(&mut tx, &mut n, &[0x00, 0x01])
            && np_add(&mut tx, &mut n, file)
            && np_add(&mut tx, &mut n, &[0x00])
            && np_add(&mut tx, &mut n, b"octet")
            && np_add(&mut tx, &mut n, &[0x00]);
        if !ok {
            puts(out, "netreq: tftp filename too long\n");
            return 2;
        }
        return np_run(sys::NETPROTO_MODE_UDP, cmd.argv[2], 69, &tx[..n], out);
    }
    puts(out, "usage: netreq tcp|udp HOST PORT TEXT...\n");
    2
}

pub fn cmd_ftpd(_shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    if cmd.argc == 2 && (cmd.argv[1] == b"--help" || cmd.argv[1] == b"-h") {
        super::cmds::help_print_topic(b"ftpd", out);
        return 0;
    }
    let sub: &[u8] = if cmd.argc >= 2 { cmd.argv[1] } else { b"start" };
    if sub == b"stop" {
        let rc = sys::ftpd_stop();
        if rc == 0 {
            puts(out, "ftpd: stopped\n");
            return 0;
        }
        puts(out, "ftpd: stop failed\n");
        return 1;
    }
    if sub == b"status" {
        let mut st = sys::FtpdStatus::default();
        if sys::ftpd_status(&mut st) != 0 {
            puts(out, "ftpd: status unavailable\n");
            return 1;
        }
        if st.active == 0 {
            puts(out, "ftpd: inactive\n");
        } else {
            puts(out, "ftpd: active port=");
            put_dec(out, st.port as u64);
            puts(out, " data=");
            puts(out, if st.data_connected != 0 { "connected" } else { "idle" });
            puts(out, " commands=");
            put_dec(out, st.commands as u64);
            puts(out, " sent=");
            put_dec(out, st.files_sent as u64);
            puts(out, " recv=");
            put_dec(out, st.files_recv as u64);
            puts(out, "\n");
        }
        return 0;
    }
    if sub == b"start" && (cmd.argc == 2 || cmd.argc == 3) {
        let mut port: u16 = 21;
        if cmd.argc == 3 {
            match np_u16(cmd.argv[2]) {
                Some(p) if p != 0 => port = p,
                _ => {
                    puts(out, "ftpd: invalid port\n");
                    return 2;
                }
            }
        }
        let rc = sys::ftpd_start(port);
        if rc == 0 {
            puts(out, "ftpd: listening on port ");
            put_dec(out, port as u64);
            puts(out, " (anonymous, passive mode; kernel root filesystem)\n");
            return 0;
        }
        puts(out, "ftpd: failed to start (check network link)\n");
        return 1;
    }
    puts(out, "usage: ftpd [start [PORT]|stop|status]\n");
    2
}

pub fn cmd_smbd(_shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    if cmd.argc == 2 && (cmd.argv[1] == b"--help" || cmd.argv[1] == b"-h") {
        super::cmds::help_print_topic(b"smbd", out);
        return 0;
    }
    let sub: &[u8] = if cmd.argc >= 2 { cmd.argv[1] } else { b"start" };
    if sub == b"stop" {
        if sys::smbd_stop() == 0 {
            puts(out, "smbd: stopped\n");
            return 0;
        }
        puts(out, "smbd: stop failed\n");
        return 1;
    }
    if sub == b"status" {
        let mut st = sys::SmbdStatus::default();
        if sys::smbd_status(&mut st) != 0 {
            puts(out, "smbd: status unavailable\n");
            return 1;
        }
        if st.active == 0 {
            puts(out, "smbd: inactive\n");
        } else {
            puts(out, "smbd: active port=");
            put_dec(out, st.port as u64);
            puts(out, " conn=");
            puts(out, if st.connected != 0 { "connected" } else { "idle" });
            puts(out, " connections=");
            put_dec(out, st.connections as u64);
            puts(out, " requests=");
            put_dec(out, st.requests as u64);
            puts(out, " reads=");
            put_dec(out, st.reads as u64);
            puts(out, " writes=");
            put_dec(out, st.writes as u64);
            puts(out, " dialect=0x");
            put_hex(out, st.dialect as u64, 4);
            puts(out, "\n");
        }
        return 0;
    }
    if sub == b"start" && (cmd.argc == 2 || cmd.argc == 3) {
        let mut port: u16 = 445;
        if cmd.argc == 3 {
            match np_u16(cmd.argv[2]) {
                Some(p) if p != 0 => port = p,
                _ => {
                    puts(out, "smbd: invalid port\n");
                    return 2;
                }
            }
        }
        if sys::smbd_start(port) == 0 {
            puts(out, "smbd: listening on port ");
            put_dec(out, port as u64);
            puts(out, " (SMB2.0.2/2.1, anonymous/NTLMSSP guest, kernel root share)\n");
            return 0;
        }
        puts(out, "smbd: failed to start (check network link)\n");
        return 1;
    }
    puts(out, "usage: smbd [start [PORT]|stop|status]\n");
    2
}

fn svc_count() -> u32 {
    let n = sys::svcmgr_count();
    if n <= 0 || n > 64 { 0 } else { n as u32 }
}

fn svc_lookup(arg: &[u8]) -> Option<u32> {
    let count = svc_count();
    let mut st = sys::SvcMgrStatus::default();
    for i in 0..count {
        if sys::svcmgr_status(i, &mut st) == 0 && st.name_bytes() == arg {
            return Some(i);
        }
    }
    if arg.is_empty() { return None; }
    let mut num: u32 = 0;
    for &b in arg {
        if b < b'0' || b > b'9' { return None; }
        num = num.saturating_mul(10).saturating_add((b - b'0') as u32);
        if num > 1024 { return None; }
    }
    if num < count { Some(num) } else { None }
}

fn svc_state_str(state: u32) -> &'static str {
    if state == sys::SVCMGR_STATE_RUNNING { "running" }
    else if state == sys::SVCMGR_STATE_FAILED { "failed" }
    else { "stopped" }
}

fn svc_onoff(v: u32) -> &'static str {
    if v != 0 { "on" } else { "off" }
}

fn svc_rc_msg(rc: i64) -> &'static str {
    if rc == sys::SVCMGR_OK { "ok" }
    else if rc == sys::SVCMGR_EBUSY { "busy (already running or port in use)" }
    else if rc == sys::SVCMGR_EINVAL { "invalid argument" }
    else { "operation failed" }
}

fn svc_print_status(out: &mut dyn Sink, st: &sys::SvcMgrStatus) {
    puts(out, "  [");
    put_dec(out, st.index as u64);
    puts(out, "] ");
    putb(out, st.name_bytes());
    puts(out, ": ");
    puts(out, svc_state_str(st.state));
    puts(out, "  autostart=");
    puts(out, svc_onoff(st.autostart));
    puts(out, "  port=");
    if st.port != 0 { put_dec(out, st.port as u64); } else { puts(out, "-"); }
    puts(out, "  pid=");
    if st.pid != 0 { put_dec(out, st.pid as u64); } else { puts(out, "-"); }
    puts(out, "  starts=");
    put_dec(out, st.starts as u64);
    puts(out, "  stops=");
    put_dec(out, st.stops as u64);
    puts(out, "  failures=");
    put_dec(out, st.failures as u64);
    puts(out, "  activity=");
    put_dec(out, st.activity as u64);
    if st.last_error != 0 {
        puts(out, "  last_error=");
        put_i64(out, st.last_error as i64);
    }
    puts(out, "\n      ");
    putb(out, st.desc_bytes());
    puts(out, "\n");
}

fn svc_print_table(out: &mut dyn Sink) {
    let count = svc_count();
    if count == 0 {
        puts(out, "svcmgr: service manager unavailable\n");
        return;
    }
    puts(out, "ID  NAME     STATE    AUTO  PORT  PID  STARTS  FAIL  ACTIVITY  DESCRIPTION\n");
    let mut st = sys::SvcMgrStatus::default();
    for i in 0..count {
        if sys::svcmgr_status(i, &mut st) != 0 {
            puts(out, "svcmgr: status unavailable\n");
            return;
        }
        put_dec(out, st.index as u64);
        puts(out, "   ");
        putb(out, st.name_bytes());
        let nl = st.name_bytes().len();
        for _ in nl..8 { putc(out, b' '); }
        puts(out, svc_state_str(st.state));
        let sl = svc_state_str(st.state).len();
        for _ in sl..8 { putc(out, b' '); }
        puts(out, "  ");
        puts(out, svc_onoff(st.autostart));
        puts(out, "    ");
        if st.port != 0 { put_dec(out, st.port as u64); } else { putc(out, b'-'); }
        puts(out, "    ");
        if st.pid != 0 { put_dec(out, st.pid as u64); } else { putc(out, b'-'); }
        puts(out, "    ");
        put_dec(out, st.starts as u64);
        puts(out, "      ");
        put_dec(out, st.failures as u64);
        puts(out, "     ");
        put_dec(out, st.activity as u64);
        puts(out, "         ");
        putb(out, st.desc_bytes());
        puts(out, "\n");
    }
}

pub fn cmd_svcmgr(_shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    if cmd.argc == 2 && (cmd.argv[1] == b"--help" || cmd.argv[1] == b"-h") {
        super::cmds::help_print_topic(b"svcmgr", out);
        return 0;
    }
    if cmd.argc == 1 || (cmd.argc == 2 && (cmd.argv[1] == b"list" || cmd.argv[1] == b"ls")) {
        svc_print_table(out);
        return 0;
    }
    let sub = cmd.argv[1];
    if sub == b"status" {
        if cmd.argc == 2 {
            svc_print_table(out);
            return 0;
        }
        if cmd.argc == 3 {
            match svc_lookup(cmd.argv[2]) {
                Some(i) => {
                    let mut st = sys::SvcMgrStatus::default();
                    if sys::svcmgr_status(i, &mut st) == 0 {
                        svc_print_status(out, &st);
                        return 0;
                    }
                    puts(out, "svcmgr: status unavailable\n");
                    return 1;
                }
                None => {
                    puts(out, "svcmgr: unknown service: ");
                    putb(out, cmd.argv[2]);
                    puts(out, "\n");
                    return 2;
                }
            }
        }
        puts(out, "usage: svcmgr status [NAME]\n");
        return 2;
    }
    let need_name = sub == b"start" || sub == b"stop" || sub == b"restart"
        || sub == b"enable" || sub == b"disable" || sub == b"set-port"
        || sub == b"port" || sub == b"autostart";
    if need_name {
        let min_argc = if sub == b"set-port" || sub == b"port" { 4 } else { 3 };
        if cmd.argc < min_argc || cmd.argc > min_argc + 1 {
            puts(out, "usage: svcmgr start|stop|restart|enable|disable|set-port NAME [PORT]\n");
            return 2;
        }
        let idx = match svc_lookup(cmd.argv[2]) {
            Some(i) => i,
            None => {
                puts(out, "svcmgr: unknown service: ");
                putb(out, cmd.argv[2]);
                puts(out, "\n");
                return 2;
            }
        };
        let mut st = sys::SvcMgrStatus::default();
        let mut have_name = false;
        if sys::svcmgr_status(idx, &mut st) == 0 {
            have_name = st.name_bytes().len() > 0;
        }
        if sub == b"enable" || sub == b"disable" || (sub == b"autostart" && cmd.argc == 4) {
            let on = if sub == b"enable" { true }
                else if sub == b"disable" { false }
                else { cmd.argv[3] == b"on" || cmd.argv[3] == b"1" || cmd.argv[3] == b"true" };
            let rc = sys::svcmgr_set_autostart(idx, on);
            if rc == 0 {
                puts(out, "svcmgr: ");
                if have_name { putb(out, st.name_bytes()); } else { put_dec(out, idx as u64); }
                puts(out, " autostart ");
                puts(out, if on { "enabled\n" } else { "disabled\n" });
                return 0;
            }
            puts(out, "svcmgr: autostart: ");
            puts(out, svc_rc_msg(rc));
            puts(out, "\n");
            return 1;
        }
        if sub == b"set-port" || sub == b"port" {
            let port = match np_u16(cmd.argv[3]) {
                Some(p) if p != 0 => p,
                _ => {
                    puts(out, "svcmgr: invalid port\n");
                    return 2;
                }
            };
            let rc = sys::svcmgr_set_port(idx, port);
            if rc == 0 {
                puts(out, "svcmgr: ");
                if have_name { putb(out, st.name_bytes()); } else { put_dec(out, idx as u64); }
                puts(out, " port set to ");
                put_dec(out, port as u64);
                puts(out, "\n");
                return 0;
            }
            puts(out, "svcmgr: set-port: ");
            puts(out, svc_rc_msg(rc));
            puts(out, "\n");
            return if rc == sys::SVCMGR_EBUSY { 1 } else { 2 };
        }
        if sub == b"start" || sub == b"restart" {
            let mut port: u16 = 0;
            if cmd.argc == 4 {
                match np_u16(cmd.argv[3]) {
                    Some(p) if p != 0 => port = p,
                    _ => {
                        puts(out, "svcmgr: invalid port\n");
                        return 2;
                    }
                }
            }
            let rc = if sub == b"start" { sys::svcmgr_start(idx, port) }
                     else { sys::svcmgr_restart(idx, port) };
            if rc == 0 {
                puts(out, "svcmgr: ");
                if have_name { putb(out, st.name_bytes()); } else { put_dec(out, idx as u64); }
                puts(out, if sub == b"start" { " started\n" } else { " restarted\n" });
                return 0;
            }
            puts(out, "svcmgr: ");
            if have_name { putb(out, st.name_bytes()); } else { put_dec(out, idx as u64); }
            puts(out, if sub == b"start" { " start: " } else { " restart: " });
            puts(out, svc_rc_msg(rc));
            puts(out, "\n");
            return 1;
        }
        if sub == b"stop" {
            let rc = sys::svcmgr_stop(idx);
            if rc == 0 {
                puts(out, "svcmgr: ");
                if have_name { putb(out, st.name_bytes()); } else { put_dec(out, idx as u64); }
                puts(out, " stopped\n");
                return 0;
            }
            puts(out, "svcmgr: stop: ");
            puts(out, svc_rc_msg(rc));
            puts(out, "\n");
            return 1;
        }
    }
    puts(out, "usage: svcmgr [list|status [NAME]|start NAME [PORT]|stop NAME|restart NAME [PORT]|enable NAME|disable NAME|set-port NAME PORT]\n");
    2
}

fn clean_print_cfg(out: &mut dyn Sink, r: &sinfo::CleanRsp) {
    puts(out, "cleanup: auto=");
    puts(out, if r.auto_enabled != 0 { "on" } else { "off" });
    puts(out, " boot=");
    puts(out, if r.run_on_boot != 0 { "on" } else { "off" });
    puts(out, " interval=");
    put_dec(out, r.interval_min as u64);
    puts(out, " max-files=");
    put_dec(out, r.max_files as u64);
    puts(out, " max-bytes=");
    put_dec(out, r.max_bytes as u64);
    puts(out, "\ncleanup: tmp=");
    puts(out, if r.clean_tmp != 0 { "on" } else { "off" });
    puts(out, " temp=");
    puts(out, if r.clean_temp != 0 { "on" } else { "off" });
    puts(out, " cache=");
    puts(out, if r.clean_cache != 0 { "on" } else { "off" });
    puts(out, " recurse=");
    puts(out, if r.recurse != 0 { "on" } else { "off" });
    puts(out, " keep-slots=");
    puts(out, if r.keep_slots != 0 { "on" } else { "off" });
    puts(out, " empty-dirs=");
    puts(out, if r.remove_empty_dirs != 0 { "on" } else { "off" });
    puts(out, " version=");
    put_dec(out, r.version as u64);
    puts(out, "\n");
}

fn clean_print_run(out: &mut dyn Sink, r: &sinfo::CleanRsp) {
    puts(out, "cleanup: last trigger=");
    puts(out, match r.last_trigger {
        1 => "boot",
        2 => "periodic",
        3 => "manual",
        _ => "none",
    });
    puts(out, " scanned=");
    put_dec(out, r.last_scanned as u64);
    puts(out, " files=");
    put_dec(out, r.last_deleted_files as u64);
    puts(out, " dirs=");
    put_dec(out, r.last_deleted_dirs as u64);
    puts(out, " freed=");
    put_dec(out, r.last_freed_bytes);
    puts(out, " skipped=");
    put_dec(out, r.last_skipped as u64);
    puts(out, " errors=");
    put_dec(out, r.last_errors as u64);
    puts(out, " cap=");
    puts(out, if r.last_limit_hit != 0 { "yes" } else { "no" });
    puts(out, " duration=");
    put_dec(out, r.last_duration_ms as u64);
    puts(out, "ms runs=");
    put_dec(out, r.runs as u64);
    puts(out, " total-freed=");
    put_dec(out, r.total_freed_bytes);
    puts(out, " uptime=");
    put_dec(out, r.last_run_uptime_sec as u64);
    puts(out, "s\n");
}

fn clean_parse_u32(s: &[u8]) -> Option<u32> {
    if s.is_empty() || s.len() > 10 {
        return None;
    }
    let mut v: u64 = 0;
    for &c in s {
        if !c.is_ascii_digit() {
            return None;
        }
        v = v * 10 + (c - b'0') as u64;
        if v > u32::MAX as u64 {
            return None;
        }
    }
    Some(v as u32)
}

fn clean_parse_bool(s: &[u8]) -> Option<u32> {
    if s == b"on" || s == b"1" || s == b"true" || s == b"yes" {
        Some(1)
    } else if s == b"off" || s == b"0" || s == b"false" || s == b"no" {
        Some(0)
    } else {
        None
    }
}

pub fn cmd_cleanup(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    const USAGE: &str = "usage: cleanup [status|run|reset|auto|boot|tmp|temp|cache|recurse|keep-slots|empty-dirs on|off|interval MIN|max-files N|max-bytes BYTES]\n";

    if cmd.argc == 2 && (cmd.argv[1] == b"--help" || cmd.argv[1] == b"-h") {
        super::cmds::help_print_topic(b"cleanup", out);
        return 0;
    }
    let port = sysinfo_port(shell);
    let sub: &[u8] = if cmd.argc >= 2 { cmd.argv[1] } else { b"status" };

    if sub == b"status" && cmd.argc <= 2 {
        match sinfo::clean_query(port) {
            Some(r) => {
                clean_print_cfg(out, &r);
                clean_print_run(out, &r);
                0
            }
            None => {
                puts(out, "cleanup: sysinfo unavailable\n");
                1
            }
        }
    } else if sub == b"run" && cmd.argc == 2 {
        match sinfo::clean_run(port) {
            Some(r) => {
                clean_print_run(out, &r);
                if r.status == sinfo::CLEAN_STATUS_OK {
                    0
                } else if r.status == sinfo::CLEAN_STATUS_BUSY {
                    puts(out, "cleanup: another cleanup is running\n");
                    1
                } else {
                    puts(out, "cleanup: run failed\n");
                    1
                }
            }
            None => {
                puts(out, "cleanup: sysinfo unavailable\n");
                1
            }
        }
    } else if sub == b"reset" && cmd.argc == 2 {
        match sinfo::clean_reset(port) {
            Some(r) => {
                puts(out, "cleanup: defaults restored\n");
                clean_print_cfg(out, &r);
                0
            }
            None => {
                puts(out, "cleanup: sysinfo unavailable\n");
                1
            }
        }
    } else {
        if cmd.argc != 3 {
            puts(out, USAGE);
            return 2;
        }
        let Some(r0) = sinfo::clean_query(port) else {
            puts(out, "cleanup: sysinfo unavailable\n");
            return 1;
        };
        let mut req = r0.policy();
        let val = cmd.argv[2];
        if sub == b"auto" || sub == b"boot" || sub == b"tmp" || sub == b"temp"
            || sub == b"cache" || sub == b"recurse" || sub == b"keep-slots"
            || sub == b"empty-dirs"
        {
            let Some(v) = clean_parse_bool(val) else {
                puts(out, "cleanup: expected on or off\n");
                return 2;
            };
            if sub == b"auto" {
                req.auto_enabled = v;
            } else if sub == b"boot" {
                req.run_on_boot = v;
            } else if sub == b"tmp" {
                req.clean_tmp = v;
            } else if sub == b"temp" {
                req.clean_temp = v;
            } else if sub == b"cache" {
                req.clean_cache = v;
            } else if sub == b"recurse" {
                req.recurse = v;
            } else if sub == b"keep-slots" {
                req.keep_slots = v;
            } else {
                req.remove_empty_dirs = v;
            }
        } else if sub == b"interval" {
            let Some(v) = clean_parse_u32(val) else {
                puts(out, "cleanup: invalid interval\n");
                return 2;
            };
            if v > 1440 {
                puts(out, "cleanup: interval must be 0..1440 minutes\n");
                return 2;
            }
            req.interval_min = v;
        } else if sub == b"max-files" {
            let Some(v) = clean_parse_u32(val) else {
                puts(out, "cleanup: invalid max-files\n");
                return 2;
            };
            if v < 1 || v > 512 {
                puts(out, "cleanup: max-files must be 1..512\n");
                return 2;
            }
            req.max_files = v;
        } else if sub == b"max-bytes" {
            let Some(v) = clean_parse_u32(val) else {
                puts(out, "cleanup: invalid max-bytes\n");
                return 2;
            };
            req.max_bytes = v;
        } else {
            puts(out, USAGE);
            return 2;
        }
        match sinfo::clean_apply(port, &req) {
            Some(r) => {
                if r.status == sinfo::CLEAN_STATUS_OK {
                    puts(out, "cleanup: ");
                    putb(out, sub);
                    puts(out, " updated\n");
                    clean_print_cfg(out, &r);
                    0
                } else {
                    puts(out, "cleanup: policy rejected\n");
                    1
                }
            }
            None => {
                puts(out, "cleanup: sysinfo unavailable\n");
                1
            }
        }
    }
}

/// Shareable, allow-listed counters only. No logs, paths, task names,
/// identity, adapter identifiers, addresses or environment variables.
pub fn cmd_health(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    if cmd.argc == 2 && cmd.argv[1] == b"--help" {
        super::cmds::help_print_topic(cmd.argv[0], out);
        return 0;
    }
    let report = cmd.argc == 2 && cmd.argv[1] == b"--report";
    if cmd.argc != 1 && !report {
        puts(out, "usage: health [--report]\n");
        return 2;
    }
    let port = sysinfo_port(shell);
    puts(out, concat!("Novus OS ", env!("NOVUS_VERSION"), "\n"));
    let mut status = 0;
    // Emit only fixed labels and aggregate numbers. Never include raw
    // logs, account names, file paths, device serials or network addresses.
    if report {
        puts(out, "build=");
        puts(out, option_env!("NOVUS_BUILD_ID").unwrap_or("local"));
        puts(out, "\narchitecture=x86_64\nboot=UEFI\n");
        match sinfo::display(port) {
            Some(display) => {
                puts(out, "display_count=");
                put_dec(out, display.count as u64);
                putc(out, b'\n');
                for (i, output) in display.out.iter().take(display.count as usize).enumerate() {
                    puts(out, "display_");
                    put_dec(out, i as u64);
                    putc(out, b'=');
                    put_dec(out, output.width as u64);
                    putc(out, b'x');
                    put_dec(out, output.height as u64);
                    putc(out, b'\n');
                }
            }
            None => {
                puts(out, "display=unavailable\n");
                status = 1;
            }
        }
    }
    if let Some(stats) = sinfo::stats(port) {
        for (label, value) in [("uptime_ticks", stats.uptime), ("tasks", stats.tasks as u64),
            ("total_KiB", stats.total_kb), ("free_KiB", stats.free_kb),
            ("ipc_dropped", stats.ipc_drop as u64)] {
            puts(out, label);
            putc(out, b'=');
            put_dec(out, value);
            putc(out, b'\n');
        }
        if stats.free_kb == 0 { status = 1; }
    } else {
        puts(out, "sysinfo=unavailable\n");
        status = 1;
    }
    if let Some(space) = fs::space("/") {
        puts(out, "root_free_bytes=");
        put_dec(out, space.free);
        putc(out, b'\n');
        if space.free == 0 { status = 1; }
    } else {
        puts(out, "root_space=unavailable\n");
        status = 1;
    }
    let network = sinfo::net(port);
    if let Some(net) = network.as_ref().filter(|_| report) {
        for (label, value) in [("adapters", net.ndev as u64), ("link_Mbps", net.speed_mbps as u64),
            ("rx_packets", net.rx_pkts), ("tx_packets", net.tx_pkts),
            ("rx_errors", net.rx_err), ("tx_errors", net.tx_err)] {
            puts(out, label);
            putc(out, b'=');
            put_dec(out, value);
            putc(out, b'\n');
        }
    }
    match network {
        None => {
            puts(out, "network=unavailable\n");
            status = 1;
        }
        Some(net) if net.ndev == 0 => puts(out, "network=no_adapter\n"),
        Some(net) if net.link == 0 => puts(out, "network=link_down\n"),
        Some(net) if net.ip == 0 => puts(out, "network=no_ipv4\n"),
        Some(_) => puts(out, "network=ipv4_configured\n"),
    }
    status
}

/// `uptime`
pub fn cmd_uptime(shell: &mut Shell, _cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let port = sysinfo_port(shell);
    let Some(st) = sinfo::stats(port) else {
        puts(out, "uptime: sysinfo unavailable\n");
        return 1;
    };
    let secs = st.uptime / 100;
    puts(out, "up ");
    put_dec(out, secs / 3600);
    putc(out, b':');
    let m = (secs / 60) % 60;
    if m < 10 {
        putc(out, b'0');
    }
    put_dec(out, m);
    putc(out, b':');
    let s = secs % 60;
    if s < 10 {
        putc(out, b'0');
    }
    put_dec(out, s);
    puts(out, ", tasks ");
    put_dec(out, st.tasks as u64);
    putc(out, b'\n');
    0
}

/// `free [-m|-k]`
pub fn cmd_free(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut mib = false;
    for k in 1..cmd.argc {
        if cmd.argv[k] == b"-m" {
            mib = true;
        }
    }
    let port = sysinfo_port(shell);
    let Some(st) = sinfo::stats(port) else {
        puts(out, "free: sysinfo unavailable\n");
        return 1;
    };
    let div = if mib { 1024 } else { 1 };
    let unit = if mib { "MiB" } else { "KiB" };
    puts(out, "              total        used        free\n");
    puts(out, "Mem:      ");
    put_dec(out, st.total_kb / div);
    putc(out, b' ');
    puts(out, unit);
    puts(out, "   ");
    put_dec(out, st.total_kb.saturating_sub(st.free_kb) / div);
    putc(out, b' ');
    puts(out, unit);
    puts(out, "   ");
    put_dec(out, st.free_kb / div);
    putc(out, b' ');
    puts(out, unit);
    putc(out, b'\n');
    0
}

/// `sleep SECONDS`
pub fn cmd_sleep(_shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    if cmd.argc < 2 {
        puts(out, "sleep: missing operand\n");
        return 1;
    }
    let Some(secs) = parse_i64(cmd.argv[1]) else {
        name_err(out, "sleep", cmd.argv[1], "invalid number");
        return 1;
    };
    if secs <= 0 {
        return 0;
    }
    let ticks = (secs as u64).saturating_mul(100);
    sys::sleep_ticks(ticks);
    0
}

/// `kill PID`
pub fn cmd_kill(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    if cmd.argc < 2 {
        puts(out, "kill: missing pid\n");
        return 1;
    }
    let Some(pid) = parse_i64(cmd.argv[1]) else {
        name_err(out, "kill", cmd.argv[1], "invalid pid");
        return 1;
    };
    if pid <= 0 {
        puts(out, "kill: invalid pid\n");
        return 1;
    }
    let port = sysinfo_port(shell);
    match sinfo::kill(port, pid as u64) {
        Some(0) => 0,
        Some(_) => {
            puts(out, "kill: operation not permitted\n");
            1
        }
        None => {
            puts(out, "kill: sysinfo unavailable\n");
            1
        }
    }
}

fn power_request(cmd: &Cmd, out: &mut dyn Sink, reboot: bool) -> i32 {
    let rc = if reboot { sys::reboot() } else { sys::power_off() };
    if rc < 0 {
        name_err(out, to_str(cmd.argv[0]), b"power request", sys::svc_error_name(rc));
        return 1;
    }
    0
}

fn power_usage(cmd: &Cmd, out: &mut dyn Sink) -> i32 {
    super::cmds::help_print_topic(cmd.argv[0], out);
    if cmd.argc == 2 && cmd.argv[1] == b"--help" { 0 } else { 2 }
}

pub fn cmd_reboot(_shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    if cmd.argc != 1 { return power_usage(cmd, out); }
    power_request(cmd, out, true)
}

pub fn cmd_poweroff(_shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    if cmd.argc != 1 { return power_usage(cmd, out); }
    power_request(cmd, out, false)
}

pub fn cmd_shutdown(_shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut reboot = None;
    let mut now = false;
    for &arg in &cmd.argv[1..cmd.argc] {
        match arg {
            b"-r" | b"--reboot" if reboot.is_none() => reboot = Some(true),
            b"-h" | b"-P" | b"--poweroff" if reboot.is_none() => reboot = Some(false),
            b"now" if !now => now = true,
            _ => return power_usage(cmd, out),
        }
    }
    power_request(cmd, out, reboot.unwrap_or(false))
}

/// `yes [STRING...]` - repeat the string until interrupted. The shell has no
/// job control, so the loop is bounded to a fixed number of lines.
pub fn cmd_yes(_shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut line = [0u8; 128];
    let mut n = 0usize;
    for k in 1..cmd.argc {
        if k > 1 && n < line.len() - 1 {
            line[n] = b' ';
            n += 1;
        }
        for &b in cmd.argv[k] {
            if n < line.len() - 1 {
                line[n] = b;
                n += 1;
            }
        }
    }
    if n == 0 {
        line[0] = b'y';
        n = 1;
    }
    for _ in 0..1024 {
        putb(out, &line[..n]);
        putc(out, b'\n');
    }
    0
}

/* ---- test / [ --------------------------------------------------------- */

/// `test EXPR` / `[ EXPR ]`
pub fn cmd_test(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut args: [&[u8]; 8] = [&[]; 8];
    let mut n = 0;
    for k in 1..cmd.argc {
        if n < 8 {
            args[n] = cmd.argv[k];
            n += 1;
        }
    }
    let _ = out;
    if n > 0 && args[0] == b"[" {
        // `[` must end with `]`.
        if args[n - 1] == b"]" {
            n -= 1;
        }
    }
    if n == 0 {
        return 1;
    }
    let mut i = 0;
    let mut negate = false;
    if args[0] == b"!" {
        negate = true;
        i = 1;
    }
    if i >= n {
        return if negate { 0 } else { 1 };
    }
    let res = match args[i] {
        b"-z" if i + 1 < n => args[i + 1].is_empty(),
        b"-n" if i + 1 < n => !args[i + 1].is_empty(),
        b"-e" | b"-f" | b"-d" | b"-r" | b"-w" | b"-x" if i + 1 < n => {
            let mut abs = [0u8; PATH_MAX];
            let l = shell.abs_path(args[i + 1], &mut abs);
            match fs::stat(to_str(&abs[..l])) {
                Some(st) => match args[i] {
                    b"-d" => st.mode == fs::MODE_DIR,
                    b"-f" => st.mode != fs::MODE_DIR,
                    _ => true,
                },
                None => false,
            }
        }
        _ => {
            // Binary comparisons: a OP b
            if i + 2 < n {
                let a = args[i];
                let op = args[i + 1];
                let b = args[i + 2];
                match op {
                    b"=" | b"==" => a == b,
                    b"!=" => a != b,
                    b"-eq" => parse_i64(a).unwrap_or(0) == parse_i64(b).unwrap_or(0),
                    b"-ne" => parse_i64(a).unwrap_or(0) != parse_i64(b).unwrap_or(0),
                    b"-lt" => parse_i64(a).unwrap_or(0) < parse_i64(b).unwrap_or(0),
                    b"-le" => parse_i64(a).unwrap_or(0) <= parse_i64(b).unwrap_or(0),
                    b"-gt" => parse_i64(a).unwrap_or(0) > parse_i64(b).unwrap_or(0),
                    b"-ge" => parse_i64(a).unwrap_or(0) >= parse_i64(b).unwrap_or(0),
                    _ => false,
                }
            } else {
                // Single non-empty string is true.
                !args[i].is_empty()
            }
        }
    };
    let ok = if negate { !res } else { res };
    if ok { 0 } else { 1 }
}
