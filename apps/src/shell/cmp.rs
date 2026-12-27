//! `cmp`: compare two files byte by byte.
//!
//! Scripts use `cmp` (often with `-s`) to test whether two files are
//! identical, or to report the first differing byte and line.  This
//! implementation supports `-s/--quiet/--silent`, `-l/--verbose`,
//! `-b/--print-bytes`, `-n/--bytes=LIMIT`, `-i/--ignore-initial=SKIP1[:SKIP2]`
//! and the positional `SKIP1`/`SKIP2` operands.  One operand may be `-` for
//! standard input; both streams are read forward in small chunks so there is
//! no fixed file-size limit and no heap use.

use super::{to_str, Cmd, Sink, Shell, Stdin, MAX_ARGS, PATH_MAX};
use crate::fs;

const CMP_HELP: &[u8] = br#"Usage: cmp [OPTION]... FILE1 [FILE2 [SKIP1 [SKIP2]]]
Compare two files byte by byte.

The optional SKIP1 and SKIP2 specify the number of bytes to skip
at the beginning of each file (zero by default).

Mandatory arguments to long options are mandatory for short options too.
  -b, --print-bytes          print differing bytes
  -i, --ignore-initial=SKIP         skip first SKIP bytes of both inputs
  -i, --ignore-initial=SKIP1:SKIP2  skip first SKIP1 bytes of FILE1 and
                                      first SKIP2 bytes of FILE2
  -l, --verbose              output byte numbers and differing byte values
  -n, --bytes=LIMIT          compare at most LIMIT bytes
  -s, --quiet, --silent      suppress all normal output
      --help                 display this help and exit
  -v, --version              output version information and exit

SKIP values may be followed by the following multiplicative suffixes:
kB 1000, K 1024, MB 1,000,000, M 1,048,576,
GB 1,000,000,000, G 1,073,741,824, and so on for T, P, E, Z, Y.

If a FILE is '-' or missing, read standard input.
Exit status is 0 if inputs are the same, 1 if different, 2 if trouble.

Report bugs to: bug-diffutils@gnu.org
GNU diffutils home page: <https://www.gnu.org/software/diffutils/>
General help using GNU software: <https://www.gnu.org/gethelp/>
"#;

/* GNU diffutils 3.8 long-option declaration order (used for ambiguous
 * prefix diagnostics), including the historical --print-chars alias. */
const CMP_LONG: &[(&[u8], u8)] = &[
    (b"print-bytes", b'b'),
    (b"print-chars", b'b'),
    (b"ignore-initial", b'i'),
    (b"verbose", b'l'),
    (b"bytes", b'n'),
    (b"silent", b's'),
    (b"quiet", b's'),
    (b"version", b'v'),
    (b"help", b'h'),
];

const BUF_CAP: usize = 4096;

fn puts(out: &mut dyn Sink, s: &str) {
    out.write(s.as_bytes());
}

fn putb(out: &mut dyn Sink, b: &[u8]) {
    out.write(b);
}

fn diag(out: &mut dyn Sink, name: &[u8], msg: &str) {
    puts(out, "cmp: ");
    putb(out, name);
    puts(out, ": ");
    puts(out, msg);
    puts(out, "\n");
}

fn try_help(out: &mut dyn Sink) {
    puts(out, "cmp: Try 'cmp --help' for more information.\n");
}

fn err_quoted(out: &mut dyn Sink, prefix: &str, val: &[u8], suffix: &str) {
    puts(out, "cmp: ");
    puts(out, prefix);
    puts(out, "'");
    putb(out, val);
    puts(out, "'");
    puts(out, suffix);
    puts(out, "\n");
    try_help(out);
}

fn conflict_ls(out: &mut dyn Sink) -> i32 {
    puts(out, "cmp: options -l and -s are incompatible\n");
    try_help(out);
    2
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

fn digits_u64(mut v: u64) -> usize {
    let mut n = 1usize;
    while v >= 10 {
        v /= 10;
        n += 1;
    }
    n
}

/* GNU cmp -l right-aligns byte numbers to the width of the largest byte
 * number it might print (bounded by the smaller input size and -n). */
fn put_u64_width(out: &mut dyn Sink, v: u64, width: usize) {
    let d = digits_u64(v);
    let mut pad = width;
    while pad > d {
        out.write(b" ");
        pad -= 1;
    }
    put_u64(out, v);
}

/* Right-aligned octal in a 3-column field; values 0..=255 always fit. */
fn put_oct3(out: &mut dyn Sink, b: u8) {
    let mut buf = [b' '; 3];
    buf[2] = b'0' + (b & 7);
    if b >= 8 {
        buf[1] = b'0' + ((b >> 3) & 7);
    }
    if b >= 64 {
        buf[0] = b'0' + ((b >> 6) & 7);
    }
    out.write(&buf);
}

/* GNU cmp style byte description: printable ASCII as-is, control bytes as
 * ^X, DEL as ^?, and high-bit bytes prefixed with M-. */
fn put_desc(out: &mut dyn Sink, b: u8) {
    if b >= 128 {
        puts(out, "M-");
        put_desc_low(out, b & 0x7f);
    } else {
        put_desc_low(out, b);
    }
}

fn put_desc_low(out: &mut dyn Sink, b: u8) {
    if b < 32 {
        out.write(&[b'^', b + 64]);
    } else if b == 127 {
        out.write(b"^?");
    } else {
        out.write(&[b]);
    }
}

fn desc_low_len(b: u8) -> usize {
    if b < 32 || b == 127 { 2 } else { 1 }
}

fn desc_len(b: u8) -> usize {
    if b >= 128 { 2 + desc_low_len(b & 0x7f) } else { desc_low_len(b) }
}

/* -l -b pads the first byte description to four columns. */
fn put_desc_pad4(out: &mut dyn Sink, b: u8) {
    put_desc(out, b);
    let mut n = desc_len(b);
    while n < 4 {
        out.write(b" ");
        n += 1;
    }
}

fn hex_digit(c: u8) -> Option<u32> {
    match c {
        b'0'..=b'9' => Some((c - b'0') as u32),
        b'a'..=b'f' => Some((c - b'a' + 10) as u32),
        b'A'..=b'F' => Some((c - b'A' + 10) as u32),
        _ => None,
    }
}

fn pow_u128(base: u128, mut exp: u32) -> Option<u128> {
    let mut v = 1u128;
    while exp > 0 {
        v = v.checked_mul(base)?;
        exp -= 1;
    }
    Some(v)
}

/* GNU diffutils uses strtoumax(spec, &p, 0) and accepts the usual
 * k/K/M/G/T/P/E/Z/Y suffixes (with B for decimal and iB for binary
 * multiples), rejecting values above INTMAX_MAX. */
fn parse_count(s: &[u8]) -> Option<u64> {
    let mut i = 0usize;
    while i < s.len() && matches!(s[i], b' ' | b'\t' | b'\n' | 0x0b | 0x0c | b'\r') {
        i += 1;
    }
    let mut neg = false;
    if i < s.len() && (s[i] == b'+' || s[i] == b'-') {
        neg = s[i] == b'-';
        i += 1;
    }
    if i >= s.len() {
        return None;
    }
    let mut acc: u128 = 0;
    if s[i] == b'0' && i + 1 < s.len() && (s[i + 1] == b'x' || s[i + 1] == b'X') {
        i += 2;
        let mut digits = 0usize;
        while i < s.len() {
            let Some(d) = hex_digit(s[i]) else { break };
            acc = acc.checked_mul(16)?.checked_add(d as u128)?;
            i += 1;
            digits += 1;
        }
        if digits == 0 {
            return None;
        }
    } else if s[i] == b'0' {
        while i < s.len() && (b'0'..=b'7').contains(&s[i]) {
            acc = acc.checked_mul(8)?.checked_add((s[i] - b'0') as u128)?;
            i += 1;
        }
    } else if (b'1'..=b'9').contains(&s[i]) {
        while i < s.len() && s[i].is_ascii_digit() {
            acc = acc.checked_mul(10)?.checked_add((s[i] - b'0') as u128)?;
            i += 1;
        }
    } else {
        return None;
    }
    let suf = &s[i..];
    let mult: u128 = if suf.is_empty() {
        1
    } else {
        let n: u32 = match suf[0] {
            b'k' | b'K' => 1,
            b'M' => 2,
            b'G' => 3,
            b'T' => 4,
            b'P' => 5,
            b'E' => 6,
            b'Z' => 7,
            b'Y' => 8,
            _ => return None,
        };
        if suf.len() == 1 {
            pow_u128(1024, n)?
        } else if suf.len() == 2 && suf[1] == b'B' {
            pow_u128(1000, n)?
        } else if suf.len() == 3 && suf[1] == b'i' && suf[2] == b'B' {
            pow_u128(1024, n)?
        } else {
            return None;
        }
    };
    let v = acc.checked_mul(mult)?;
    if v > i64::MAX as u128 {
        return None;
    }
    if neg && v != 0 {
        return None;
    }
    Some(v as u64)
}

/* -i INITAL accepts SKIP or SKIP1:SKIP2.  On a bad second component GNU
 * reports just the substring after the colon; a bad first component reports
 * the whole operand. */
fn parse_skip(s: &[u8]) -> Result<(u64, u64), &[u8]> {
    let mut colon = None;
    for (i, &c) in s.iter().enumerate() {
        if c == b':' {
            colon = Some(i);
            break;
        }
    }
    match colon {
        None => match parse_count(s) {
            Some(v) => Ok((v, v)),
            None => Err(s),
        },
        Some(at) => {
            let a = match parse_count(&s[..at]) {
                Some(v) => v,
                None => return Err(s),
            };
            let rest = &s[at + 1..];
            let b = match parse_count(rest) {
                Some(v) => v,
                None => return Err(rest),
            };
            Ok((a, b))
        }
    }
}

struct Stream {
    fd: u64,
    is_stdin: bool,
    buf: [u8; BUF_CAP],
    pos: usize,
    len: usize,
    eof: bool,
}

impl Stream {
    fn file(fd: u64) -> Stream {
        Stream { fd, is_stdin: false, buf: [0; BUF_CAP], pos: 0, len: 0, eof: false }
    }

    fn stdin() -> Stream {
        Stream { fd: 0, is_stdin: true, buf: [0; BUF_CAP], pos: 0, len: 0, eof: false }
    }

    fn fill(&mut self, stdin: &mut Stdin) -> bool {
        if self.pos < self.len {
            return true;
        }
        if self.eof {
            return false;
        }
        let n = if self.is_stdin {
            stdin.read(&mut self.buf)
        } else {
            let r = fs::read(self.fd, &mut self.buf);
            if r < 0 {
                0
            } else {
                r as usize
            }
        };
        self.pos = 0;
        self.len = n;
        if n == 0 {
            self.eof = true;
            return false;
        }
        true
    }

    fn next(&mut self, stdin: &mut Stdin) -> Option<u8> {
        if !self.fill(stdin) {
            return None;
        }
        let b = self.buf[self.pos];
        self.pos += 1;
        Some(b)
    }
}

struct Side {
    stream: Stream,
    bytes: u64,
    line: u64,
}

impl Side {
    fn new(stream: Stream) -> Side {
        Side { stream, bytes: 0, line: 1 }
    }

    fn next(&mut self, stdin: &mut Stdin) -> Option<u8> {
        let b = self.stream.next(stdin)?;
        self.bytes += 1;
        Some(b)
    }

    /* Consume `skip` bytes before comparison.  GNU cmp treats the skipped
     * prefix as not part of the comparison: byte offsets, line numbers and
     * EOF counts all restart at 1/0 after the skip. */
    fn skip(&mut self, skip: u64, stdin: &mut Stdin) {
        let mut left = skip;
        while left > 0 {
            if self.stream.next(stdin).is_none() {
                break;
            }
            left -= 1;
        }
        self.bytes = 0;
        self.line = 1;
    }
}

fn skip_diag(out: &mut dyn Sink, name: &[u8], side: &Side, verbose: bool, quiet: bool) {
    if quiet {
        return;
    }
    puts(out, "cmp: EOF on ");
    putb(out, name);
    if side.bytes == 0 {
        puts(out, " which is empty\n");
    } else {
        puts(out, " after byte ");
        put_u64(out, side.bytes);
        if !verbose {
            puts(out, ", in line ");
            put_u64(out, side.line);
        }
        puts(out, "\n");
    }
}

fn abs_cmp_path(shell: &Shell, name: &[u8], out: &mut [u8]) -> usize {
    if name.is_empty() {
        return 0;
    }
    /* GNU cmp never expands a leading tilde: the shell does that before
     * exec, so a quoted "~" stays a literal relative name. */
    if name[0] == b'~' {
        if name.len() + 2 > out.len() {
            return 0;
        }
        let mut tmp = [0u8; PATH_MAX];
        if name.len() + 2 > tmp.len() {
            return 0;
        }
        tmp[0] = b'.';
        tmp[1] = b'/';
        tmp[2..2 + name.len()].copy_from_slice(name);
        return shell.abs_path(&tmp[..2 + name.len()], out);
    }
    shell.abs_path(name, out)
}

pub(super) fn cmd_cmp(
    shell: &mut Shell,
    cmd: &Cmd,
    stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    let mut quiet = false;
    let mut verbose = false;
    let mut print_bytes = false;
    let mut limit: u64 = i64::MAX as u64;
    let mut skip1: u64 = 0;
    let mut skip2: u64 = 0;
    let mut ops = [0usize; MAX_ARGS];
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
            let mut eq = None;
            for (j, &c) in body.iter().enumerate() {
                if c == b'=' {
                    eq = Some(j);
                    break;
                }
            }
            let name = &body[..eq.unwrap_or(body.len())];
            let mut count = 0usize;
            let mut found: usize = usize::MAX;
            for (j, &(lname, _)) in CMP_LONG.iter().enumerate() {
                if name.is_empty() || lname.starts_with(name) {
                    count += 1;
                    if found == usize::MAX {
                        found = j;
                    }
                }
            }
            if count == 0 {
                err_quoted(out, "unrecognized option ", a, "");
                return 2;
            }
            if count > 1 {
                puts(out, "cmp: option '");
                putb(out, a);
                puts(out, "' is ambiguous; possibilities:");
                for &(lname, _) in CMP_LONG.iter() {
                    if name.is_empty() || lname.starts_with(name) {
                        puts(out, " '--");
                        putb(out, lname);
                        puts(out, "'");
                    }
                }
                puts(out, "\n");
                try_help(out);
                return 2;
            }
            let (lname, kind) = CMP_LONG[found];
            if kind != b'i' && kind != b'n' {
                if eq.is_some() {
                    puts(out, "cmp: option '--");
                    putb(out, lname);
                    puts(out, "' doesn't allow an argument\n");
                    try_help(out);
                    return 2;
                }
                match kind {
                    b'b' => print_bytes = true,
                    b'l' => {
                        verbose = true;
                        if quiet {
                            return conflict_ls(out);
                        }
                    }
                    b's' => {
                        quiet = true;
                        if verbose {
                            return conflict_ls(out);
                        }
                    }
                    b'v' => {
                        puts(out, "cmp (Novus OS nsh) 1.0\n");
                        return 0;
                    }
                    b'h' => {
                        out.write(CMP_HELP);
                        return 0;
                    }
                    _ => {}
                }
                i += 1;
                continue;
            }
            let val: &[u8];
            if let Some(at) = eq {
                val = &body[at + 1..];
                i += 1;
            } else if i + 1 < cmd.argc {
                val = cmd.argv[i + 1];
                i += 2;
            } else {
                puts(out, "cmp: option '--");
                putb(out, lname);
                puts(out, "' requires an argument\n");
                try_help(out);
                return 2;
            }
            if kind == b'n' {
                match parse_count(val) {
                    Some(v) => {
                        if v < limit {
                            limit = v;
                        }
                    }
                    None => {
                        err_quoted(out, "invalid --bytes value ", val, "");
                        return 2;
                    }
                }
            } else {
                match parse_skip(val) {
                    Ok((a1, b1)) => {
                        if a1 > skip1 {
                            skip1 = a1;
                        }
                        if b1 > skip2 {
                            skip2 = b1;
                        }
                    }
                    Err(bad) => {
                        err_quoted(out, "invalid --ignore-initial value ", bad, "");
                        return 2;
                    }
                }
            }
            continue;
        }
        if !only_operands && a.len() >= 2 && a[0] == b'-' {
            let mut k = 1usize;
            let mut consumed_next = false;
            while k < a.len() {
                let c = a[k];
                match c {
                    b'b' | b'c' => print_bytes = true,
                    b'l' => {
                        verbose = true;
                        if quiet {
                            return conflict_ls(out);
                        }
                    }
                    b's' => {
                        quiet = true;
                        if verbose {
                            return conflict_ls(out);
                        }
                    }
                    b'v' => {
                        puts(out, "cmp (Novus OS nsh) 1.0\n");
                        return 0;
                    }
                    b'i' | b'n' => {
                        let val: &[u8] = if k + 1 < a.len() {
                            &a[k + 1..]
                        } else if i + 1 < cmd.argc {
                            consumed_next = true;
                            cmd.argv[i + 1]
                        } else {
                            err_quoted(out, "option requires an argument -- ", &[c], "");
                            return 2;
                        };
                        if c == b'n' {
                            match parse_count(val) {
                                Some(v) => {
                                    if v < limit {
                                        limit = v;
                                    }
                                }
                                None => {
                                    err_quoted(out, "invalid --bytes value ", val, "");
                                    return 2;
                                }
                            }
                        } else {
                            match parse_skip(val) {
                                Ok((x, y)) => {
                                    if x > skip1 {
                                        skip1 = x;
                                    }
                                    if y > skip2 {
                                        skip2 = y;
                                    }
                                }
                                Err(bad) => {
                                    err_quoted(out, "invalid --ignore-initial value ", bad, "");
                                    return 2;
                                }
                            }
                        }
                        break;
                    }
                    _ => {
                        err_quoted(out, "invalid option -- ", &[c], "");
                        return 2;
                    }
                }
                k += 1;
            }
            i += 1;
            if consumed_next {
                i += 1;
            }
            continue;
        }
        ops[nops] = i;
        nops += 1;
        i += 1;
    }

    if nops == 0 {
        let last: &[u8] = if cmd.argc > 0 { cmd.argv[cmd.argc - 1] } else { b"cmp" };
        err_quoted(out, "missing operand after ", last, "");
        return 2;
    }
    /* Positional SKIP operands apply to FILE1/FILE2 and combine with -i by
     * taking the larger value for each side, as GNU cmp does.  They are
     * validated before an excess fifth operand is diagnosed. */
    if nops >= 3 {
        match parse_count(cmd.argv[ops[2]]) {
            Some(v) => {
                if v > skip1 {
                    skip1 = v;
                }
            }
            None => {
                err_quoted(out, "invalid --ignore-initial value ", cmd.argv[ops[2]], "");
                return 2;
            }
        }
        if nops >= 4 {
            match parse_count(cmd.argv[ops[3]]) {
                Some(v) => {
                    if v > skip2 {
                        skip2 = v;
                    }
                }
                None => {
                    err_quoted(out, "invalid --ignore-initial value ", cmd.argv[ops[3]], "");
                    return 2;
                }
            }
        }
    }

    if nops > 4 {
        err_quoted(out, "extra operand ", cmd.argv[ops[4]], "");
        return 2;
    }

    let name1 = cmd.argv[ops[0]];
    let name2: &[u8] = if nops >= 2 { cmd.argv[ops[1]] } else { b"-" };

    /* GNU cmp treats `- -` (including a single '-' when FILE2 defaults to
     * stdin) as equal without reading stdin. */
    if name1 == b"-" && name2 == b"-" {
        return 0;
    }

    let mut abs1 = [0u8; PATH_MAX];
    let mut abs2 = [0u8; PATH_MAX];
    let mut n1 = 0usize;
    let mut n2 = 0usize;
    let mut meta1: Option<fs::Stat> = None;
    let mut meta2: Option<fs::Stat> = None;

    if name1 != b"-" {
        n1 = abs_cmp_path(shell, name1, &mut abs1);
        if n1 == 0 {
            if !quiet {
                diag(out, name1, "No such file or directory");
            }
            return 2;
        }
        match fs::stat(to_str(&abs1[..n1])) {
            Some(st) => meta1 = Some(st),
            None => {
                if !quiet {
                    diag(out, name1, "No such file or directory");
                }
                return 2;
            }
        }
    }
    if name2 != b"-" {
        n2 = abs_cmp_path(shell, name2, &mut abs2);
        if n2 == 0 {
            if !quiet {
                diag(out, name2, "No such file or directory");
            }
            return 2;
        }
        match fs::stat(to_str(&abs2[..n2])) {
            Some(st) => meta2 = Some(st),
            None => {
                if !quiet {
                    diag(out, name2, "No such file or directory");
                }
                return 2;
            }
        }
    }

    /* Same path after normalization and same skip: GNU exits 0 without
     * reading, even for directories (and only after diagnosing a missing
     * path above). */
    if name1 != b"-" && name2 != b"-" && skip1 == skip2 && n1 == n2
        && abs1[..n1] == abs2[..n2]
    {
        return 0;
    }

    /* Directory checks happen after both operands are found and are not
     * suppressed by -s. */
    if let Some(st) = meta1 {
        if st.mode == fs::MODE_DIR {
            diag(out, name1, "Is a directory");
            return 2;
        }
    }
    if let Some(st) = meta2 {
        if st.mode == fs::MODE_DIR {
            diag(out, name2, "Is a directory");
            return 2;
        }
    }

    let mut f1 = if name1 == b"-" {
        Stream::stdin()
    } else {
        match fs::open(to_str(&abs1[..n1]), false) {
            Some(fd) => Stream::file(fd),
            None => {
                if !quiet {
                    diag(out, name1, "Permission denied");
                }
                return 2;
            }
        }
    };
    let f2 = if name2 == b"-" {
        Stream::stdin()
    } else {
        match fs::open(to_str(&abs2[..n2]), false) {
            Some(fd) => Stream::file(fd),
            None => {
                if !quiet {
                    diag(out, name2, "Permission denied");
                }
                close_stream(&mut f1);
                return 2;
            }
        }
    };

    let mut s1 = Side::new(f1);
    let mut s2 = Side::new(f2);
    s1.skip(skip1, stdin);
    s2.skip(skip2, stdin);

    let mut max_bytes = limit;
    if let Some(st) = meta1 {
        let rem = st.size.saturating_sub(skip1);
        if rem < max_bytes {
            max_bytes = rem;
        }
    }
    if let Some(st) = meta2 {
        let rem = st.size.saturating_sub(skip2);
        if rem < max_bytes {
            max_bytes = rem;
        }
    }
    let offset_width = digits_u64(max_bytes);

    let mut off = 0u64;
    let mut differ = false;
    let rc;

    if limit == 0 {
        rc = 0;
    } else {
        loop {
            if off >= limit {
                rc = if differ { 1 } else { 0 };
                break;
            }
            let a = s1.next(stdin);
            let b = s2.next(stdin);
            match (a, b) {
                (None, None) => {
                    rc = if differ { 1 } else { 0 };
                    break;
                }
                (Some(_), None) => {
                    skip_diag(out, name2, &s2, verbose, quiet);
                    rc = 1;
                    break;
                }
                (None, Some(_)) => {
                    skip_diag(out, name1, &s1, verbose, quiet);
                    rc = 1;
                    break;
                }
                (Some(x), Some(y)) => {
                    off += 1;
                    if x != y {
                        if verbose {
                            put_u64_width(out, off, offset_width);
                            out.write(b" ");
                            put_oct3(out, x);
                            if print_bytes {
                                out.write(b" ");
                                put_desc_pad4(out, x);
                            }
                            out.write(b" ");
                            put_oct3(out, y);
                            if print_bytes {
                                out.write(b" ");
                                put_desc(out, y);
                            }
                            out.write(b"\n");
                            differ = true;
                        } else {
                            if !quiet {
                                putb(out, name1);
                                out.write(b" ");
                                putb(out, name2);
                                if print_bytes {
                                    puts(out, " differ: byte ");
                                } else {
                                    puts(out, " differ: char ");
                                }
                                put_u64(out, off);
                                puts(out, ", line ");
                                put_u64(out, s1.line);
                                if print_bytes {
                                    puts(out, " is ");
                                    put_oct3(out, x);
                                    out.write(b" ");
                                    put_desc(out, x);
                                    out.write(b" ");
                                    put_oct3(out, y);
                                    out.write(b" ");
                                    put_desc(out, y);
                                }
                                out.write(b"\n");
                            }
                            rc = 1;
                            break;
                        }
                    }
                    if x == b'\n' {
                        s1.line += 1;
                    }
                    if y == b'\n' {
                        s2.line += 1;
                    }
                }
            }
        }
    }
    close_stream(&mut s1.stream);
    close_stream(&mut s2.stream);
    rc
}

fn close_stream(s: &mut Stream) {
    if !s.is_stdin {
        fs::close(s.fd);
    }
}
