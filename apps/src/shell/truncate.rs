//! `truncate`: shrink or extend files to a specified size (GNU coreutils 8.32).
//!
//! Supports `-c/--no-create`, `-o/--io-blocks` (4096-byte blocks),
//! `-r/--reference=FILE`, and GNU size expressions with `+ - < > / %`
//! modifiers and decimal/binary unit suffixes.  Diagnostics, option
//! abbreviation/ambiguity handling, quoting and path error classification
//! follow GNU coreutils 8.32.

use super::{to_str, Cmd, Sink, Shell, MAX_ARGS, PATH_MAX};
use crate::fs;
use crate::sys::{
    SVC_EACCES, SVC_EIO, SVC_EISDIR, SVC_EFBIG, SVC_ENAMETOOLONG, SVC_ENOENT, SVC_ENOSPC,
    SVC_ENOTDIR, SVC_EOVERFLOW, SVC_EROFS,
};

const TRUNC_HELP: &str = r#"Usage: truncate OPTION... FILE...
Shrink or extend the size of each FILE to the specified size

A FILE argument that does not exist is created.

If a FILE is larger than the specified size, the extra data is lost.
If a FILE is shorter, it is extended and the sparse extended part (hole)
reads as zero bytes.

Mandatory arguments to long options are mandatory for short options too.
  -c, --no-create        do not create any files
  -o, --io-blocks        treat SIZE as number of IO blocks instead of bytes
  -r, --reference=RFILE  base size on RFILE
  -s, --size=SIZE        set or adjust the file size by SIZE bytes
      --help     display this help and exit
      --version  output version information and exit

The SIZE argument is an integer and optional unit (example: 10K is 10*1024).
Units are K,M,G,T,P,E,Z,Y (powers of 1024) or KB,MB,... (powers of 1000).
Binary prefixes can be used, too: KiB=K, MiB=M, and so on.

SIZE may also be prefixed by one of the following modifying characters:
'+' extend by, '-' reduce by, '<' at most, '>' at least,
'/' round down to multiple of, '%' round up to multiple of.

GNU coreutils online help: <https://www.gnu.org/software/coreutils/>
Report any translation bugs to <https://translationproject.org/team/>
Full documentation <https://www.gnu.org/software/coreutils/truncate>
or available locally via: info '(coreutils) truncate invocation'
"#;

const TRUNC_BLOCK: u64 = 4096;

const TRUNC_LONG: [&[u8]; 6] = [
    b"no-create",
    b"io-blocks",
    b"reference",
    b"size",
    b"help",
    b"version",
];

fn puts(out: &mut dyn Sink, s: &str) { out.write(s.as_bytes()); }
fn putb(out: &mut dyn Sink, b: &[u8]) { out.write(b); }

fn try_help(out: &mut dyn Sink) {
    puts(out, "Try 'truncate --help' for more information.\n");
}

fn put_filename(out: &mut dyn Sink, name: &[u8]) {
    super::cut::put_filename_always(out, name);
}

fn invalid_number(out: &mut dyn Sink, arg: &[u8]) {
    puts(out, "truncate: Invalid number: ");
    super::cut::quote_to(out, arg);
    puts(out, "\n");
}

fn overflow_number(out: &mut dyn Sink, arg: &[u8]) {
    puts(out, "truncate: Invalid number: ");
    super::cut::quote_to(out, arg);
    puts(out, ": Value too large for defined data type\n");
}

fn cannot_open(out: &mut dyn Sink, name: &[u8], reason: &str) {
    puts(out, "truncate: cannot open ");
    put_filename(out, name);
    puts(out, " for writing: ");
    puts(out, reason);
    puts(out, "\n");
}

fn cannot_stat(out: &mut dyn Sink, name: &[u8], reason: &str) {
    puts(out, "truncate: cannot stat ");
    put_filename(out, name);
    puts(out, ": ");
    puts(out, reason);
    puts(out, "\n");
}

fn put_u64(out: &mut dyn Sink, mut x: u64) {
    let mut buf = [0u8; 20];
    let mut idx = buf.len();
    if x == 0 {
        puts(out, "0");
        return;
    }
    while x > 0 {
        idx -= 1;
        buf[idx] = b'0' + (x % 10) as u8;
        x /= 10;
    }
    out.write(&buf[idx..]);
}

enum SuffixMult {
    Valid(u64),
    Overflow,
    Invalid,
}

fn suffix_mult(s: &[u8]) -> SuffixMult {
    if s.is_empty() { return SuffixMult::Valid(1); }
    if s.len() != 1 && s.len() != 2 && s.len() != 3 { return SuffixMult::Invalid; }
    let base = s[0];
    let power = match base {
        b'K' | b'k' => 1u32,
        b'M' | b'm' => 2,
        b'G' | b'g' => 3,
        b'T' | b't' => 4,
        b'P' | b'p' => 5,
        b'E' | b'e' => 6,
        b'Z' | b'z' => 7,
        b'Y' | b'y' => 8,
        _ => return SuffixMult::Invalid,
    };
    let mult_base: u64 = if s.len() == 1 {
        1024
    } else if s.len() == 2 && s[1] == b'B' {
        1000
    } else if s.len() == 3 && s[1] == b'i' && s[2] == b'B' {
        1024
    } else { return SuffixMult::Invalid; };
    let mut r = 1u64;
    let mut p = power;
    while p > 0 {
        /* Z/Y multipliers exceed 64 bits; that is a numeric overflow when
         * the coefficient is nonzero, but "0Z" is still accepted as zero. */
        r = match r.checked_mul(mult_base) {
            Some(v) => v,
            None => return SuffixMult::Overflow,
        };
        p -= 1;
    }
    SuffixMult::Valid(r)
}

#[derive(Clone, Copy, PartialEq)]
enum Mode { Set, Add, Sub, AtMost, AtLeast, RoundDown, RoundUp }

struct SizeSpec { mode: Mode, value: u64 }

fn is_space(b: u8) -> bool {
    matches!(b, b' ' | 0x09 | 0x0a | 0x0b | 0x0c | 0x0d)
}

fn parse_size(arg: &[u8], io_blocks: bool, out: &mut dyn Sink) -> Option<SizeSpec> {
    let mut s = arg;
    while !s.is_empty() && is_space(s[0]) { s = &s[1..]; }
    if s.is_empty() { invalid_number(out, s); return None; }
    /* The diagnostic quotes the number after leading blanks and any
     * comparison/rounding operator (< > / %), but keeps a + or - sign:
     * GNU's xstrtoimax sees "+5Z" as one number, while "<5Z" strips '<'. */
    let mut diag = s;
    let mut mode = Mode::Set;
    let mut had_sign = false;
    match s[0] {
        b'+' | b'-' => {
            mode = if s[0] == b'+' { Mode::Add } else { Mode::Sub };
            had_sign = true;
            s = &s[1..];
            if s.is_empty() || !(s[0] >= b'0' && s[0] <= b'9') {
                invalid_number(out, diag);
                return None;
            }
        }
        b'<' | b'>' | b'/' | b'%' => {
            mode = match s[0] {
                b'<' => Mode::AtMost, b'>' => Mode::AtLeast,
                b'/' => Mode::RoundDown, _ => Mode::RoundUp,
            };
            s = &s[1..];
            while !s.is_empty() && is_space(s[0]) { s = &s[1..]; }
            diag = s;
            if s.is_empty() || (s[0] == b'+' || s[0] == b'-') {
                if !s.is_empty() && (s[0] == b'+' || s[0] == b'-') {
                    puts(out, "truncate: multiple relative modifiers specified\n");
                    try_help(out);
                    return None;
                }
                invalid_number(out, diag);
                return None;
            }
        }
        _ => {}
    }
    let mut val: u64 = 0;
    let mut any = false;
    let mut overflow = false;
    while !s.is_empty() && s[0] >= b'0' && s[0] <= b'9' {
        any = true;
        let d = (s[0] - b'0') as u64;
        match val.checked_mul(10).and_then(|v| v.checked_add(d)) {
            Some(v) => val = v,
            None => overflow = true,
        }
        s = &s[1..];
    }
    let sm = suffix_mult(s);
    if let SuffixMult::Invalid = sm {
        invalid_number(out, diag);
        return None;
    }
    if !any {
        /* GNU accepts a bare scale ("K", "MiB") as one unit, but not after
         * a + or - sign ("+K" is an invalid number). */
        if had_sign {
            invalid_number(out, diag);
            return None;
        }
        match sm {
            SuffixMult::Valid(_) => { val = 1; }
            SuffixMult::Overflow => { overflow_number(out, diag); return None; }
            SuffixMult::Invalid => unreachable!(),
        }
    }
    let mult = match sm {
        SuffixMult::Valid(m) => m,
        SuffixMult::Overflow => {
            /* 0Z/0Y are zero regardless of the overflowing multiplier. */
            if overflow || val != 0 {
                overflow_number(out, diag);
                return None;
            }
            1
        }
        SuffixMult::Invalid => unreachable!(),
    };
    if overflow {
        overflow_number(out, diag);
        return None;
    }
    val = match val.checked_mul(mult) {
        Some(v) => v,
        None => { overflow_number(out, diag); return None; }
    };
    if io_blocks {
        val = match val.checked_mul(TRUNC_BLOCK) {
            Some(v) => v,
            None => { overflow_number(out, diag); return None; }
        };
    }
    /* GNU parses with xstrtoimax/off_t limits: positive values may reach
     * INT64_MAX, while a "-" modifier also accepts the magnitude of INT64_MIN
     * (which simply reduces the file to zero). */
    let max_value: u64 = if mode == Mode::Sub { 1u64 << 63 } else { i64::MAX as u64 };
    if val > max_value {
        overflow_number(out, diag);
        return None;
    }
    if matches!(mode, Mode::RoundDown | Mode::RoundUp) && val == 0 {
        puts(out, "truncate: division by zero\n");
        return None;
    }
    Some(SizeSpec { mode, value: val })
}

enum ApplyErr { Overflow }

fn apply_size(cur: u64, spec: &SizeSpec) -> Result<u64, ApplyErr> {
    match spec.mode {
        Mode::Set => Ok(spec.value),
        Mode::Add => cur.checked_add(spec.value)
            .filter(|&v| v <= i64::MAX as u64)
            .ok_or(ApplyErr::Overflow),
        Mode::Sub => Ok(cur.saturating_sub(spec.value)),
        Mode::AtMost => Ok(core::cmp::min(cur, spec.value)),
        Mode::AtLeast => Ok(core::cmp::max(cur, spec.value)),
        Mode::RoundDown => {
            /* parse_size rejects a zero divisor before any file is opened. */
            if spec.value == 0 { return Ok(cur); }
            Ok(cur - cur % spec.value)
        }
        Mode::RoundUp => {
            if spec.value == 0 { return Ok(cur); }
            if cur % spec.value == 0 {
                Ok(cur)
            } else {
                (cur / spec.value).checked_add(1)
                    .and_then(|q| q.checked_mul(spec.value))
                    .filter(|&v| v <= i64::MAX as u64)
                    .ok_or(ApplyErr::Overflow)
            }
        }
    }
}

fn errno_text(code: i64) -> &'static str {
    match code {
        SVC_ENOENT => "No such file or directory",
        SVC_EISDIR => "Is a directory",
        SVC_ENOTDIR => "Not a directory",
        SVC_EACCES => "Permission denied",
        SVC_EFBIG => "File too large",
        SVC_ENAMETOOLONG => "File name too long",
        SVC_ENOSPC => "No space left on device",
        SVC_EROFS => "Read-only file system",
        SVC_EOVERFLOW => "Value too large for defined data type",
        SVC_EIO => "Input/output error",
        _ => "Invalid argument",
    }
}

/// Resolve an operand without shell tilde expansion or path normalization.
/// Keeping the raw spelling lets the VFS report trailing-slash and `.`/`..`
/// traversal errors like GNU open(2)/stat(2), and makes `~` a literal name.
fn abs_trunc_path(shell: &Shell, input: &[u8], out: &mut [u8; PATH_MAX]) -> Result<usize, i64> {
    if input.is_empty() {
        return Err(SVC_ENOENT);
    }
    if input[0] == b'/' {
        if input.len() >= PATH_MAX {
            return Err(SVC_ENAMETOOLONG);
        }
        out[..input.len()].copy_from_slice(input);
        return Ok(input.len());
    }
    let cwd = &shell.cwd[..shell.cwd_len];
    if cwd.is_empty() || cwd.len() >= PATH_MAX {
        return Err(SVC_ENAMETOOLONG);
    }
    let mut n = cwd.len();
    out[..n].copy_from_slice(cwd);
    if out[n - 1] != b'/' {
        if n + 1 >= PATH_MAX { return Err(SVC_ENAMETOOLONG); }
        out[n] = b'/';
        n += 1;
    }
    if n + input.len() >= PATH_MAX {
        return Err(SVC_ENAMETOOLONG);
    }
    out[n..n + input.len()].copy_from_slice(input);
    n += input.len();
    Ok(n)
}

const PATH_TARGET_CREATE: u8 = 0;
const PATH_TARGET_NO_CREATE: u8 = 1;
const PATH_REFERENCE: u8 = 2;

fn append_component(cur: &mut [u8; PATH_MAX], cur_len: &mut usize, comp: &[u8]) -> bool {
    let mut n = *cur_len;
    if n > 1 {
        if cur[n - 1] != b'/' {
            if n + 1 >= PATH_MAX { return false; }
            cur[n] = b'/';
            n += 1;
        }
    }
    if n + comp.len() >= PATH_MAX { return false; }
    cur[n..n + comp.len()].copy_from_slice(comp);
    *cur_len = n + comp.len();
    true
}

/// Walk the lexical components and classify path errors before the kernel's
/// normalizing resolver hides trailing-slash and non-directory `.`/`..` cases.
fn lexical_path_error(path: &[u8], mode: u8) -> i64 {
    let trailing = path.last() == Some(&b'/');
    let mut starts = [0usize; 128];
    let mut lens = [0usize; 128];
    let mut ncomp = 0usize;
    let mut i = 0usize;
    while i < path.len() {
        while i < path.len() && path[i] == b'/' { i += 1; }
        if i >= path.len() { break; }
        let st = i;
        while i < path.len() && path[i] != b'/' { i += 1; }
        if ncomp >= starts.len() { return SVC_ENAMETOOLONG; }
        starts[ncomp] = st;
        lens[ncomp] = i - st;
        ncomp += 1;
    }
    if ncomp == 0 { return 0; }
    let mut cur = [0u8; PATH_MAX];
    cur[0] = b'/';
    let mut cur_len = 1usize;
    let mut idx = 0usize;
    while idx < ncomp {
        let comp = &path[starts[idx]..starts[idx] + lens[idx]];
        let is_last = idx + 1 == ncomp;
        if comp == b"." {
            if is_last { return 0; }
            idx += 1;
            continue;
        }
        if comp == b".." {
            if is_last { return 0; }
            if cur_len > 1 {
                let mut j = cur_len;
                while j > 0 && cur[j - 1] != b'/' { j -= 1; }
                if j > 1 { cur_len = j - 1; } else { cur_len = 1; cur[0] = b'/'; }
            }
            idx += 1;
            continue;
        }
        let mut cand = cur;
        let mut cand_len = cur_len;
        if !append_component(&mut cand, &mut cand_len, comp) {
            return SVC_ENAMETOOLONG;
        }
        let ap = to_str(&cand[..cand_len]);
        let st = fs::stat(ap);
        if !is_last {
            match st {
                None => return SVC_ENOENT,
                Some(s) if s.mode != fs::MODE_DIR => return SVC_ENOTDIR,
                Some(_) => {
                    cur = cand;
                    cur_len = cand_len;
                }
            }
            idx += 1;
            continue;
        }
        match st {
            Some(s) if s.mode == fs::MODE_DIR => return 0,
            Some(_) => {
                if trailing {
                    return if mode == PATH_TARGET_CREATE { SVC_EISDIR } else { SVC_ENOTDIR };
                }
                return 0;
            }
            None => {
                if trailing {
                    return if mode == PATH_TARGET_CREATE { SVC_EISDIR } else { SVC_ENOENT };
                }
                return 0;
            }
        }
    }
    0
}

pub(super) fn cmd_truncate(shell: &mut Shell, cmd: &Cmd, _stdin: &mut super::Stdin, out: &mut dyn Sink) -> i32 {
    let mut no_create = false;
    let mut io_blocks = false;
    let mut reference: Option<&[u8]> = None;
    let mut size_arg: Option<&[u8]> = None;
    let mut ops = [0usize; MAX_ARGS];
    let mut nops = 0usize;
    let mut i = 1usize;
    let mut only_ops = false;
    while i < cmd.argc {
        let a = cmd.argv[i];
        if !only_ops && a == b"--" { only_ops = true; i += 1; continue; }
        if !only_ops && a.len() > 2 && a[0] == b'-' && a[1] == b'-' {
            let body = &a[2..];
            let mut eq = None;
            let mut q = 0usize;
            while q < body.len() { if body[q] == b'=' { eq = Some(q); break; } q += 1; }
            let key = match eq { Some(q) => &body[..q], None => body };
            let mut matches: [&[u8]; 6] = [b""; 6];
            let mut mcount = 0usize;
            for name in TRUNC_LONG {
                let hit = if key.is_empty() { true } else { name.starts_with(key) };
                if hit && mcount < matches.len() {
                    matches[mcount] = name;
                    mcount += 1;
                }
            }
            if mcount == 0 {
                puts(out, "truncate: unrecognized option '--");
                putb(out, body);
                puts(out, "'\n");
                try_help(out);
                return 1;
            }
            if mcount > 1 {
                puts(out, "truncate: option '--");
                putb(out, body);
                puts(out, "' is ambiguous; possibilities:");
                for m in matches.iter().take(mcount) {
                    puts(out, " '--");
                    putb(out, m);
                    puts(out, "'");
                }
                puts(out, "\n");
                try_help(out);
                return 1;
            }
            let name = matches[0];
            if name == b"help" || name == b"version" {
                if eq.is_some() {
                    puts(out, "truncate: option '--");
                    putb(out, name);
                    puts(out, "' doesn't allow an argument\n");
                    try_help(out);
                    return 1;
                }
                if name == b"help" { puts(out, TRUNC_HELP); }
                else { puts(out, "truncate (Novus OS nsh) 1.0\n"); }
                return 0;
            }
            if name == b"reference" || name == b"size" {
                let val: &[u8] = if let Some(q) = eq {
                    &body[q + 1..]
                } else {
                    if i + 1 >= cmd.argc {
                        puts(out, "truncate: option '--");
                        putb(out, name);
                        puts(out, "' requires an argument\n");
                        try_help(out);
                        return 1;
                    }
                    i += 1;
                    cmd.argv[i]
                };
                if name == b"reference" { reference = Some(val); } else { size_arg = Some(val); }
            } else {
                if eq.is_some() {
                    puts(out, "truncate: option '--");
                    putb(out, name);
                    puts(out, "' doesn't allow an argument\n");
                    try_help(out);
                    return 1;
                }
                if name == b"no-create" { no_create = true; } else { io_blocks = true; }
            }
            i += 1;
            continue;
        }
        if !only_ops && a.len() >= 2 && a[0] == b'-' && a != b"-" {
            let mut q = 1usize;
            while q < a.len() {
                match a[q] {
                    b'c' => no_create = true,
                    b'o' => io_blocks = true,
                    b'r' | b's' => {
                        let is_ref = a[q] == b'r';
                        let val: &[u8] = if q + 1 < a.len() {
                            &a[q + 1..]
                        } else {
                            if i + 1 >= cmd.argc {
                                puts(out, "truncate: option requires an argument -- '");
                                out.write(&[a[q]]);
                                puts(out, "'\n");
                                try_help(out);
                                return 1;
                            }
                            i += 1;
                            cmd.argv[i]
                        };
                        if is_ref { reference = Some(val); } else { size_arg = Some(val); }
                        break;
                    }
                    ch => {
                        puts(out, "truncate: invalid option -- '");
                        out.write(&[ch]);
                        puts(out, "'\n");
                        try_help(out);
                        return 1;
                    }
                }
                q += 1;
            }
            i += 1;
            continue;
        }
        ops[nops] = i;
        nops += 1;
        i += 1;
    }

    if size_arg.is_none() && reference.is_none() {
        puts(out, "truncate: you must specify either '--size' or '--reference'\n");
        try_help(out);
        return 1;
    }
    /* GNU validates SIZE (including division by zero and off_t range) before
     * checking for missing file operands or touching the reference file. */
    let spec: Option<SizeSpec> = if let Some(sarg) = size_arg {
        match parse_size(sarg, io_blocks, out) { Some(s) => Some(s), None => return 1 }
    } else { None };
    if reference.is_some() {
        if let Some(sp) = spec.as_ref() {
            if matches!(sp.mode, Mode::Set) {
                puts(out, "truncate: you must specify a relative '--size' with '--reference'\n");
                try_help(out);
                return 1;
            }
        }
    }
    if nops == 0 {
        puts(out, "truncate: missing file operand\n");
        try_help(out);
        return 1;
    }
    let mut ref_size: Option<u64> = None;
    if let Some(rname) = reference {
        let mut abs = [0u8; PATH_MAX];
        match abs_trunc_path(shell, rname, &mut abs) {
            Err(code) => {
                cannot_stat(out, rname, errno_text(code));
                return 1;
            }
            Ok(n) => {
                let code = lexical_path_error(&abs[..n], PATH_REFERENCE);
                if code != 0 {
                    cannot_stat(out, rname, errno_text(code));
                    return 1;
                }
                let st = fs::stat(to_str(&abs[..n]));
                let Some(st) = st else {
                    cannot_stat(out, rname, "No such file or directory");
                    return 1;
                };
                ref_size = Some(st.size);
            }
        }
    }

    let mut rc = 0i32;
    for k in 0..nops {
        let name = cmd.argv[ops[k]];
        let mut abs = [0u8; PATH_MAX];
        let n = match abs_trunc_path(shell, name, &mut abs) {
            Ok(n) => n,
            Err(code) => {
                if no_create && code == SVC_ENOENT { continue; }
                cannot_open(out, name, errno_text(code));
                rc = 1;
                continue;
            }
        };
        let pcheck = lexical_path_error(
            &abs[..n],
            if no_create { PATH_TARGET_NO_CREATE } else { PATH_TARGET_CREATE },
        );
        if pcheck != 0 {
            if no_create && pcheck == SVC_ENOENT { continue; }
            cannot_open(out, name, errno_text(pcheck));
            rc = 1;
            continue;
        }
        let ap = to_str(&abs[..n]);
        let flags = if no_create { fs::O_WRONLY } else { fs::O_WRONLY | fs::O_CREAT };
        let fd = match fs::openat(fs::AT_FDCWD, ap, flags) {
            Ok(f) => f,
            Err(code) => {
                if no_create && code == SVC_ENOENT { continue; }
                cannot_open(out, name, errno_text(code));
                rc = 1;
                continue;
            }
        };
        let cur = match fs::fstat(fd) {
            Ok(st) => st.size,
            Err(_) => 0,
        };
        let base = ref_size.unwrap_or(cur);
        let target = match spec.as_ref() {
            Some(sp) => match apply_size(base, sp) {
                Ok(v) => v,
                Err(ApplyErr::Overflow) => {
                    fs::close(fd);
                    puts(out, "truncate: overflow extending size of file ");
                    put_filename(out, name);
                    puts(out, "\n");
                    rc = 1;
                    continue;
                }
            },
            None => base,
        };
        let r = fs::ftruncate(fd, target);
        fs::close(fd);
        if r < 0 {
            puts(out, "truncate: failed to truncate ");
            put_filename(out, name);
            puts(out, " at ");
            put_u64(out, target);
            puts(out, " bytes: ");
            puts(out, errno_text(r));
            puts(out, "\n");
            rc = 1;
        }
    }
    rc
}