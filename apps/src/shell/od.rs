//! `od`: dump files in octal and other formats.
//!
//! nsh had no `od` builtin, so inspecting binary data (`od -An -tx1 file`,
//! `od -c`, `od -j 0x10 -N 32`) failed with "od: command not found". Input is
//! streamed in fixed blocks with no heap allocation; multiple files are
//! concatenated seamlessly and blocks may span file boundaries. Supported
//! GNU-compatible options: `-A RADIX` (d/o/x/n), `-j SKIP`, `-N LIMIT`, `-v`,
//! `-w[BYTES]`, `-t TYPE` (a/c/d/u/o/x with sizes 1/2/4/8 and default size
//! 4 for numeric types), the traditional aliases `-a -b -c -d -o -x`,
//! `-S BYTES` / `--strings[=BYTES]` (dump NUL-terminated runs of printable
//! characters at least BYTES long, default 3), a trailing `z` on any type
//! (hexl-style printable trailer per line), GNU `-f`/`f4`/`f8`/`fL` floating
//! point (x87 80-bit long double in 16-byte slots), `--traditional` offset/label operands (plus the obsolescent short
//! format aliases), and matching long options.
//! Multiple `-t` types print one aligned line per type for each block, like
//! GNU od.

use super::{to_str, Cmd, Sink, Shell, Stdin, MAX_ARGS, PATH_MAX};
use crate::fs;
use core::cell::UnsafeCell;
use core::fmt::Write as _;

const OD_USAGE_ERR: &[u8] = b"Try 'od --help' for more information.\n";
const OD_HELP: &[u8] = br#"Usage: od [OPTION]... [FILE]...
  or:  od [-abcdfilosx]... [FILE] [[+]OFFSET[.][b]]
  or:  od --traditional [OPTION]... [FILE] [[+]OFFSET[.][b] [+][LABEL][.][b]]

Write an unambiguous representation, octal bytes by default,
of FILE to standard output.  With more than one FILE argument,
concatenate them in the listed order to form the input.

With no FILE, or when FILE is -, read standard input.

If first and second call formats both apply, the second format is assumed
if the last operand begins with + or (if there are 2 operands) a digit.
An OFFSET operand means -j OFFSET.  LABEL is the pseudo-address
at first byte printed, incremented when dump is progressing.
For OFFSET and LABEL, a 0x or 0X prefix indicates hexadecimal;
suffixes may be . for octal and b for multiply by 512.

Mandatory arguments to long options are mandatory for short options too.
  -A, --address-radix=RADIX   output format for file offsets; RADIX is one
                                of [doxn], for Decimal, Octal, Hex or None
      --endian={big|little}   swap input bytes according the specified order
  -j, --skip-bytes=BYTES      skip BYTES input bytes first
  -N, --read-bytes=BYTES      limit dump to BYTES input bytes
  -S BYTES, --strings[=BYTES]  output strings of at least BYTES graphic chars;
                                3 is implied when BYTES is not specified
  -t, --format=TYPE           select output format or formats
  -v, --output-duplicates     do not use * to mark line suppression
  -w[BYTES], --width[=BYTES]  output BYTES bytes per output line;
                                32 is implied when BYTES is not specified
      --traditional           accept arguments in third form above
      --help     display this help and exit
      --version  output version information and exit


Traditional format specifications may be intermixed; they accumulate:
  -a   same as -t a,  select named characters, ignoring high-order bit
  -b   same as -t o1, select octal bytes
  -c   same as -t c,  select printable characters or backslash escapes
  -d   same as -t u2, select unsigned decimal 2-byte units
  -f   same as -t fF, select floats
  -i   same as -t dI, select decimal ints
  -l   same as -t dL, select decimal longs
  -o   same as -t o2, select octal 2-byte units
  -s   same as -t d2, select decimal 2-byte units
  -x   same as -t x2, select hexadecimal 2-byte units


TYPE is made up of one or more of these specifications:
  a          named character, ignoring high-order bit
  c          printable character or backslash escape
  d[SIZE]    signed decimal, SIZE bytes per integer
  f[SIZE]    floating point, SIZE bytes per float
  o[SIZE]    octal, SIZE bytes per integer
  u[SIZE]    unsigned decimal, SIZE bytes per integer
  x[SIZE]    hexadecimal, SIZE bytes per integer

SIZE is a number.  For TYPE in [doux], SIZE may also be C for
sizeof(char), S for sizeof(short), I for sizeof(int) or L for
sizeof(long).  If TYPE is f, SIZE may also be F for sizeof(float), D
for sizeof(double) or L for sizeof(long double).

Adding a z suffix to any type displays printable characters at the end of
each output line.


BYTES is hex with 0x or 0X prefix, and may have a multiplier suffix:
  b    512
  KB   1000
  K    1024
  MB   1000*1000
  M    1024*1024
and so on for G, T, P, E, Z, Y.
Binary prefixes can be used, too: KiB=K, MiB=M, and so on.

GNU coreutils online help: <https://www.gnu.org/software/coreutils/>
Report any translation bugs to <https://translationproject.org/team/>
Full documentation <https://www.gnu.org/software/coreutils/od>
or available locally via: info '(coreutils) od invocation'
"#;
const DEFAULT_WIDTH: usize = 16;
const OPTIONAL_WIDTH: usize = 32;
const MAX_WIDTH: usize = 4096;
const MAX_TYPES: usize = 16;

/* Previous full block for `*` duplicate suppression. */
struct PrevStore(UnsafeCell<[u8; MAX_WIDTH]>);
unsafe impl Sync for PrevStore {}
static PREV: PrevStore = PrevStore(UnsafeCell::new([0u8; MAX_WIDTH]));

const STRBUF_MAX: usize = 64 * 1024;
struct StrBuf(UnsafeCell<[u8; STRBUF_MAX]>);
unsafe impl Sync for StrBuf {}
static STRBUF: StrBuf = StrBuf(UnsafeCell::new([0u8; STRBUF_MAX]));

#[derive(Clone, Copy, PartialEq)]
enum Radix {
    Oct,
    Dec,
    Hex,
    None,
}

#[derive(Clone, Copy, PartialEq)]
enum AddrStyle {
    Std,
    None,
    Paren,
    Label,
}

#[derive(Clone, Copy, PartialEq)]
enum Kind {
    Named,   /* a */
    Char,    /* c */
    Signed,  /* d */
    Unsigned,/* u */
    Octal,   /* o */
    Hex,     /* x */
    Float,   /* f */
}

#[derive(Clone, Copy)]
struct TypeSpec {
    kind: Kind,
    size: usize,
    trailer: bool,
}

impl TypeSpec {
    fn none() -> TypeSpec {
        TypeSpec { kind: Kind::Octal, size: 2, trailer: false }
    }
    fn fw(&self) -> usize {
        match self.kind {
            Kind::Named => 4,
            Kind::Char => 4,
            Kind::Signed => match self.size {
                1 => 5,
                2 => 7,
                4 => 12,
                _ => 21,
            },
            Kind::Unsigned => match self.size {
                1 => 4,
                2 => 6,
                4 => 11,
                _ => 21,
            },
            Kind::Octal => match self.size {
                1 => 4,
                2 => 7,
                4 => 12,
                _ => 23,
            },
            Kind::Hex => match self.size {
                1 => 3,
                2 => 5,
                4 => 9,
                _ => 17,
            },
            Kind::Float => match self.size {
                4 => 16,
                8 => 25,
                _ => 30,
            },
        }
    }
}

struct Plan {
    radix: Radix,
    addr_style: AddrStyle,
    pseudo_start: Option<u64>,
    pseudo_offset: u64,
    skip: u64,
    limit: Option<u64>,
    verbose: bool,
    width: usize,
    strings_min: Option<u64>,
    swap: bool,
    traditional: bool,
    modern: bool,
    help: bool,
    version: bool,
    types: [TypeSpec; MAX_TYPES],
    ntypes: usize,
    ops: [usize; MAX_ARGS],
    nops: usize,
}

impl Plan {
    fn new() -> Plan {
        Plan {
            radix: Radix::Oct,
            addr_style: AddrStyle::Std,
            pseudo_start: None,
            pseudo_offset: 0,
            skip: 0,
            limit: None,
            verbose: false,
            width: DEFAULT_WIDTH,
            strings_min: None,
            swap: false,
            traditional: false,
            modern: false,
            help: false,
            version: false,
            types: [TypeSpec::none(); MAX_TYPES],
            ntypes: 0,
            ops: [0; MAX_ARGS],
            nops: 0,
        }
    }
    fn add_type(&mut self, k: Kind, size: usize) -> bool {
        self.add_type_z(k, size, false)
    }
    fn add_type_z(&mut self, k: Kind, size: usize, trailer: bool) -> bool {
        if self.ntypes >= MAX_TYPES {
            return false;
        }
        self.types[self.ntypes] = TypeSpec { kind: k, size, trailer };
        self.ntypes += 1;
        true
    }
}

fn puts(out: &mut dyn Sink, s: &str) {
    out.write(s.as_bytes());
}

fn putb(out: &mut dyn Sink, b: &[u8]) {
    out.write(b);
}

fn try_help(out: &mut dyn Sink) {
    putb(out, OD_USAGE_ERR);
}

fn bad_short(out: &mut dyn Sink, c: u8) {
    puts(out, "od: invalid option -- '");
    out.write(&[c]);
    puts(out, "'\n");
    try_help(out);
}

fn short_needs_arg(out: &mut dyn Sink, c: u8) {
    puts(out, "od: option requires an argument -- '");
    out.write(&[c]);
    puts(out, "'\n");
    try_help(out);
}

fn long_bool_arg(out: &mut dyn Sink, name: &[u8]) {
    puts(out, "od: option '--");
    putb(out, name);
    puts(out, "' doesn't allow an argument\n");
    try_help(out);
}

fn long_needs_arg(out: &mut dyn Sink, name: &[u8]) {
    puts(out, "od: option '--");
    putb(out, name);
    puts(out, "' requires an argument\n");
    try_help(out);
}

fn parse_count(arg: &[u8]) -> Option<u64> {
    if arg.is_empty() {
        return None;
    }
    let mut end = arg.len();
    let mut mul: u64 = 1;
    let last = arg[arg.len() - 1];
    match last {
        b'b' => {
            mul = 512;
            end -= 1;
        }
        b'K' | b'k' => {
            mul = 1024;
            end -= 1;
        }
        b'M' | b'm' => {
            mul = 1024 * 1024;
            end -= 1;
        }
        b'G' | b'g' => {
            mul = 1024 * 1024 * 1024;
            end -= 1;
        }
        b'T' | b't' => {
            mul = 1024u64 * 1024 * 1024 * 1024;
            end -= 1;
        }
        _ => {}
    }
    if end == 0 {
        return None;
    }
    let s = &arg[..end];
    let mut base: u64 = 10;
    let mut i = 0usize;
    if s.len() >= 2 && s[0] == b'0' && (s[1] == b'x' || s[1] == b'X') {
        base = 16;
        i = 2;
        if i == s.len() {
            return None;
        }
    } else if s.len() > 1 && s[0] == b'0' {
        base = 8;
        i = 1;
    }
    let mut v: u64 = 0;
    while i < s.len() {
        let b = s[i];
        let d = if b >= b'0' && b <= b'9' {
            (b - b'0') as u64
        } else if b >= b'a' && b <= b'f' {
            (b - b'a' + 10) as u64
        } else if b >= b'A' && b <= b'F' {
            (b - b'A' + 10) as u64
        } else {
            return None;
        };
        if d >= base {
            return None;
        }
        v = v.checked_mul(base)?.checked_add(d)?;
        i += 1;
    }
    v.checked_mul(mul)
}

fn parse_type_arg(arg: &[u8], p: &mut Plan, out: &mut dyn Sink) -> bool {
    if arg.is_empty() {
        puts(out, "od: invalid type string '';\nthis system doesn't provide a 0-byte integral type\n");
        return false;
    }
    let mut i = 0usize;
    while i < arg.len() {
        if arg[i] == b',' {
            i += 1;
            continue;
        }
        let c = arg[i];
        i += 1;
        let kind = match c {
            b'a' => Kind::Named,
            b'c' => Kind::Char,
            b'd' => Kind::Signed,
            b'u' => Kind::Unsigned,
            b'o' => Kind::Octal,
            b'x' => Kind::Hex,
            b'f' => Kind::Float,
            _ => {
                puts(out, "od: invalid character '");
                out.write(&[c]);
                puts(out, "' in type string '");
                putb(out, arg);
                puts(out, "'\n");
                return false;
            }
        };
        let mut size: usize = 0;
        let mut has_size = false;
        let mut first_digit = b'0';
        while i < arg.len() && arg[i].is_ascii_digit() {
            if !has_size {
                first_digit = arg[i];
            }
            has_size = true;
            size = size.saturating_mul(10).saturating_add((arg[i] - b'0') as usize);
            i += 1;
        }
        if !has_size && i < arg.len() && kind != Kind::Named && kind != Kind::Char {
            if kind == Kind::Float {
                match arg[i] {
                    b'F' => {
                        size = 4;
                        has_size = true;
                        i += 1;
                    }
                    b'D' => {
                        size = 8;
                        has_size = true;
                        i += 1;
                    }
                    b'L' => {
                        size = 16;
                        has_size = true;
                        i += 1;
                    }
                    _ => {}
                }
            } else {
                match arg[i] {
                    b'C' => {
                        size = 1;
                        has_size = true;
                        i += 1;
                    }
                    b'S' => {
                        size = 2;
                        has_size = true;
                        i += 1;
                    }
                    b'I' => {
                        size = 4;
                        has_size = true;
                        i += 1;
                    }
                    b'L' => {
                        size = 8;
                        has_size = true;
                        i += 1;
                    }
                    _ => {}
                }
            }
        }
        let mut trailer = false;
        if i < arg.len() && arg[i] == b'z' {
            trailer = true;
            i += 1;
        }
        if i < arg.len()
            && arg[i] != b','
            && !matches!(arg[i], b'a' | b'c' | b'd' | b'u' | b'o' | b'x' | b'f')
        {
            let bad = arg[i];
            puts(out, "od: invalid character '");
            out.write(&[bad]);
            puts(out, "' in type string '");
            putb(out, arg);
            puts(out, "'\n");
            return false;
        }
        if kind == Kind::Named || kind == Kind::Char {
            if has_size {
                puts(out, "od: invalid character '");
                out.write(&[first_digit]);
                puts(out, "' in type string '");
                putb(out, arg);
                puts(out, "'\n");
                return false;
            }
            size = 1;
        } else if !has_size {
            size = if kind == Kind::Float { 8 } else { 4 };
        }
        if kind == Kind::Float {
            if size != 4 && size != 8 && size != 16 {
                puts(out, "od: invalid type string '");
                putb(out, arg);
                puts(out, "';\nthis system doesn't provide a ");
                let mut buf = [0u8; 32];
                let n = fmt_uint(size as u64, 10, 1, &mut buf).len;
                putb(out, &buf[..n]);
                puts(out, "-byte floating point type\n");
                return false;
            }
        } else if size != 1 && size != 2 && size != 4 && size != 8 {
            puts(out, "od: invalid type string '");
            putb(out, arg);
            puts(out, "';\nthis system doesn't provide a ");
            let mut buf = [0u8; 32];
            let n = fmt_uint(size as u64, 10, 1, &mut buf).len;
            putb(out, &buf[..n]);
            puts(out, "-byte integral type\n");
            return false;
        }
        if !p.add_type_z(kind, size, trailer) {
            puts(out, "od: too many output types (limit 16)\n");
            return false;
        }
    }
    true
}

fn set_radix(p: &mut Plan, arg: &[u8], out: &mut dyn Sink) -> bool {
    /* GNU od's `-A`/`--address-radix` parses only the first character and
     * silently ignores any trailing ones (`-Ad2`, `-Axf`, `-Axxxx` all mean
     * d/x/x respectively).  Legacy scripts use trailing digits for width
     * hints, so rejecting a longer argument broke working invocations. */
    if !arg.is_empty() {
        match arg[0] {
            b'd' => {
                p.radix = Radix::Dec;
                p.addr_style = AddrStyle::Std;
                return true;
            }
            b'o' => {
                p.radix = Radix::Oct;
                p.addr_style = AddrStyle::Std;
                return true;
            }
            b'x' => {
                p.radix = Radix::Hex;
                p.addr_style = AddrStyle::Std;
                return true;
            }
            b'n' => {
                p.radix = Radix::None;
                p.addr_style = AddrStyle::None;
                return true;
            }
            _ => {}
        }
    }
    puts(out, "od: invalid output address radix '");
    if !arg.is_empty() {
        out.write(&[arg[0]]);
    }
    puts(out, "'; it must be one character from [doxn]\n");
    false
}

fn parse_string_min(arg: &[u8], is_long: bool, out: &mut dyn Sink) -> Option<u64> {
    let flag: &str = if is_long { "--strings" } else { "-S" };
    /* kind: 0 invalid, 1 invalid suffix in, 2 too large */
    let bad = |kind: u8, out: &mut dyn Sink| {
        puts(out, "od: ");
        if kind == 0 {
            puts(out, "invalid ");
        } else if kind == 1 {
            puts(out, "invalid suffix in ");
        }
        puts(out, flag);
        puts(out, " argument '");
        putb(out, arg);
        puts(out, "'");
        if kind == 2 {
            puts(out, " too large");
        }
        puts(out, "\n");
    };
    if arg.is_empty() {
        bad(0, out);
        return None;
    }
    let mut i = 0usize;
    if arg[0] == b'+' {
        i = 1;
    }
    if i >= arg.len() {
        bad(0, out);
        return None;
    }
    let mut base: u64 = 10;
    if arg[i] == b'0' && i + 1 < arg.len() && (arg[i + 1] == b'x' || arg[i + 1] == b'X') {
        base = 16;
        i += 2;
        if i >= arg.len() || !arg[i].is_ascii_hexdigit() {
            bad(1, out);
            return None;
        }
    } else if arg[i] == b'0' && i + 1 < arg.len() {
        base = 8;
        i += 1;
    }
    let mut v: u64 = 0;
    let mut digits = 0usize;
    while i < arg.len() {
        let b = arg[i];
        let d = if b >= b'0' && b <= b'9' {
            Some((b - b'0') as u64)
        } else if b >= b'a' && b <= b'f' {
            Some((b - b'a' + 10) as u64)
        } else if b >= b'A' && b <= b'F' {
            Some((b - b'A' + 10) as u64)
        } else {
            None
        };
        match d {
            Some(d) if d < base => {
                match v.checked_mul(base).and_then(|x| x.checked_add(d)) {
                    Some(nv) => v = nv,
                    None => {
                        bad(2, out);
                        return None;
                    }
                }
                digits += 1;
                i += 1;
            }
            Some(_) => break,
            None => break,
        }
    }
    if digits == 0 {
        bad(0, out);
        return None;
    }
    if i < arg.len() {
        if i + 1 != arg.len() {
            bad(1, out);
            return None;
        }
        let mul: Option<u64> = match arg[i] {
            b'b' => Some(512),
            b'k' | b'K' => Some(1024),
            b'm' | b'M' => Some(1024 * 1024),
            b'G' => Some(1024u64 * 1024 * 1024),
            b'T' => Some(1024u64 * 1024 * 1024 * 1024),
            b'P' => Some(1024u64 * 1024 * 1024 * 1024 * 1024),
            b'E' => Some(1024u64 * 1024 * 1024 * 1024 * 1024 * 1024),
            b'Z' => Some(0),
            b'Y' => Some(0),
            _ => None,
        };
        match mul {
            None => {
                bad(1, out);
                return None;
            }
            Some(0) => {
                if v != 0 {
                    bad(2, out);
                    return None;
                }
            }
            Some(m) => match v.checked_mul(m) {
                Some(nv) => v = nv,
                None => {
                    bad(2, out);
                    return None;
                }
            },
        }
    }
    Some(v)
}

fn parse_endian(arg: &[u8], p: &mut Plan, out: &mut dyn Sink) -> bool {
    let print_valid = |out: &mut dyn Sink| {
        puts(out, "Valid arguments are:\n  - 'little'\n  - 'big'\n");
        try_help(out);
    };
    let is_big = b"big".starts_with(arg);
    let is_little = b"little".starts_with(arg);
    if arg.is_empty() || (is_big && is_little) {
        puts(out, "od: ambiguous argument '");
        putb(out, arg);
        puts(out, "' for '--endian'\n");
        print_valid(out);
        return false;
    }
    if !is_big && !is_little {
        puts(out, "od: invalid argument '");
        putb(out, arg);
        puts(out, "' for '--endian'\n");
        print_valid(out);
        return false;
    }
    let host_big = cfg!(target_endian = "big");
    p.swap = if is_big { !host_big } else { host_big };
    true
}

fn parse_old_offset(arg: &[u8]) -> Option<u64> {
    if arg.is_empty() {
        return None;
    }
    let mut s = arg;
    if s[0] == b'+' {
        s = &s[1..];
        if s.is_empty() {
            return None;
        }
    }
    if s.iter().any(|&c| c == b'.') {
        return None;
    }
    let radix: u64;
    let mut k = 0usize;
    if s.len() >= 2 && s[0] == b'0' && (s[1] == b'x' || s[1] == b'X') {
        radix = 16;
        k = 2;
        if k >= s.len() {
            return None;
        }
    } else {
        radix = 8;
    }
    let start = k;
    let mut v = 0u64;
    while k < s.len() {
        let c = s[k];
        let d = if c >= b'0' && c <= b'9' {
            (c - b'0') as u64
        } else if radix == 16 && c >= b'a' && c <= b'f' {
            10 + (c - b'a') as u64
        } else if radix == 16 && c >= b'A' && c <= b'F' {
            10 + (c - b'A') as u64
        } else {
            break;
        };
        if d >= radix {
            break;
        }
        v = match v.checked_mul(radix).and_then(|x| x.checked_add(d)) {
            Some(x) => x,
            None => return None,
        };
        k += 1;
    }
    if k == start {
        return None;
    }
    let mut mul = 1u64;
    if k < s.len() {
        match s[k] {
            b'b' => mul = 512,
            b'B' => mul = 1024,
            _ => return None,
        }
        k += 1;
        if k < s.len() {
            return None;
        }
    }
    v.checked_mul(mul)
}

const OD_LONGS: [&[u8]; 11] = [
    b"skip-bytes", b"address-radix", b"read-bytes", b"format",
    b"output-duplicates", b"strings", b"traditional", b"width",
    b"endian", b"help", b"version",
];

fn od_long_resolve(key: &[u8]) -> (usize, usize) {
    let mut first = 0usize;
    let mut count = 0usize;
    let mut exact: Option<usize> = None;
    let mut idx = 0usize;
    while idx < OD_LONGS.len() {
        let name = OD_LONGS[idx];
        if name.starts_with(key) {
            if count == 0 {
                first = idx;
            }
            count += 1;
            if name.len() == key.len() {
                exact = Some(idx);
            }
        }
        idx += 1;
    }
    if let Some(e) = exact { (e, 1) } else { (first, count) }
}

fn apply_long_value(name: &[u8], val: &[u8], p: &mut Plan, out: &mut dyn Sink) -> bool {
    if name == b"address-radix" {
        p.modern = true;
        set_radix(p, val, out)
    } else if name == b"skip-bytes" {
        p.modern = true;
        match parse_count(val) {
            Some(v) => { p.skip = v; true }
            None => {
                puts(out, "od: invalid -j argument '");
                putb(out, val);
                puts(out, "'\n");
                false
            }
        }
    } else if name == b"read-bytes" {
        p.modern = true;
        match parse_count(val) {
            Some(v) => { p.limit = Some(v); true }
            None => {
                puts(out, "od: invalid -N argument '");
                putb(out, val);
                puts(out, "'\n");
                false
            }
        }
    } else if name == b"format" {
        p.modern = true;
        parse_type_arg(val, p, out)
    } else if name == b"width" {
        p.modern = true;
        match parse_count(val) {
            Some(0) => { p.width = 0; true }
            Some(v) if v <= MAX_WIDTH as u64 => { p.width = v as usize; true }
            Some(_) => {
                puts(out, "od: width too large (limit 4096)\n");
                false
            }
            None => {
                puts(out, "od: invalid width '");
                putb(out, val);
                puts(out, "'\n");
                false
            }
        }
    } else if name == b"strings" {
        p.modern = true;
        match parse_string_min(val, true, out) {
            Some(v) => { p.strings_min = Some(v); true }
            None => false,
        }
    } else if name == b"endian" {
        parse_endian(val, p, out)
    } else {
        true
    }
}

fn parse_opts<'a>(cmd: &'a Cmd, out: &mut dyn Sink) -> Option<Plan> {
    let mut p = Plan::new();
    let mut i = 1usize;
    let mut literal = false;
    while i < cmd.argc {
        let a = cmd.argv[i];
        i += 1;
        if literal || a == b"-" || a.len() == 0 || a[0] != b'-' {
            if p.nops >= MAX_ARGS {
                puts(out, "od: too many operands\n");
                return None;
            }
            p.ops[p.nops] = i - 1;
            p.nops += 1;
            continue;
        }
        if a == b"--" {
            literal = true;
            continue;
        }
        if a.len() > 2 && a[0] == b'-' && a[1] == b'-' {
            let raw = &a[2..];
            let eq_at = raw.iter().position(|&c| c == b'=');
            let key: &[u8] = match eq_at {
                Some(q) => &raw[..q],
                None => raw,
            };
            let val_part: Option<&[u8]> = match eq_at {
                Some(q) => Some(&raw[q + 1..]),
                None => None,
            };
            let (idx, count) = od_long_resolve(key);
            if count == 0 {
                puts(out, "od: unrecognized option '");
                putb(out, a);
                puts(out, "'\n");
                try_help(out);
                return None;
            }
            if count > 1 {
                puts(out, "od: option '");
                putb(out, a);
                puts(out, "' is ambiguous; possibilities:");
                let mut q = 0usize;
                while q < OD_LONGS.len() {
                    if OD_LONGS[q].starts_with(key) {
                        puts(out, " '--");
                        putb(out, OD_LONGS[q]);
                        puts(out, "'");
                    }
                    q += 1;
                }
                puts(out, "\n");
                try_help(out);
                return None;
            }
            let name = OD_LONGS[idx];
            let bool_opt = name == b"output-duplicates"
                || name == b"traditional" || name == b"help" || name == b"version";
            let need_arg = name == b"address-radix" || name == b"skip-bytes"
                || name == b"read-bytes" || name == b"format" || name == b"endian";
            if let Some(val) = val_part {
                if bool_opt {
                    long_bool_arg(out, name);
                    return None;
                }
                if !apply_long_value(name, val, &mut p, out) {
                    return None;
                }
            } else if need_arg {
                if i >= cmd.argc {
                    long_needs_arg(out, name);
                    return None;
                }
                let val = cmd.argv[i];
                i += 1;
                if !apply_long_value(name, val, &mut p, out) {
                    return None;
                }
            } else if name == b"strings" {
                p.modern = true;
                p.strings_min = Some(3);
            } else if name == b"traditional" {
                p.traditional = true;
            } else if name == b"output-duplicates" {
                p.modern = true;
                p.verbose = true;
            } else if name == b"width" {
                p.modern = true;
                p.width = OPTIONAL_WIDTH;
            } else if name == b"help" {
                p.help = true;
            } else if name == b"version" {
                p.version = true;
            }
            continue;
        }
        let mut j = 1usize;
        while j < a.len() {
            let c = a[j];
            j += 1;
            match c {
                b'v' => {
                    p.modern = true;
                    p.verbose = true;
                }
                b'b' => {
                    if !p.add_type(Kind::Octal, 1) {
                        puts(out, "od: too many output types (limit 16)\n");
                        return None;
                    }
                }
                b'c' => {
                    if !p.add_type(Kind::Char, 1) {
                        puts(out, "od: too many output types (limit 16)\n");
                        return None;
                    }
                }
                b'd' => {
                    if !p.add_type(Kind::Unsigned, 2) {
                        puts(out, "od: too many output types (limit 16)\n");
                        return None;
                    }
                }
                b'f' => {
                    if !p.add_type(Kind::Float, 4) {
                        puts(out, "od: too many output types (limit 16)\n");
                        return None;
                    }
                }
                b'D' => {
                    if !p.add_type(Kind::Unsigned, 4) {
                        puts(out, "od: too many output types (limit 16)\n");
                        return None;
                    }
                }
                b'e' => {
                    if !p.add_type(Kind::Float, 8) {
                        puts(out, "od: too many output types (limit 16)\n");
                        return None;
                    }
                }
                b'F' => {
                    if !p.add_type(Kind::Float, 8) {
                        puts(out, "od: too many output types (limit 16)\n");
                        return None;
                    }
                }
                b'H' | b'X' => {
                    if !p.add_type(Kind::Hex, 4) {
                        puts(out, "od: too many output types (limit 16)\n");
                        return None;
                    }
                }
                b'I' | b'L' => {
                    if !p.add_type(Kind::Signed, 8) {
                        puts(out, "od: too many output types (limit 16)\n");
                        return None;
                    }
                }
                b'O' => {
                    if !p.add_type(Kind::Octal, 4) {
                        puts(out, "od: too many output types (limit 16)\n");
                        return None;
                    }
                }
                b'B' => {
                    if !p.add_type(Kind::Octal, 2) {
                        puts(out, "od: too many output types (limit 16)\n");
                        return None;
                    }
                }
                b'h' => {
                    if !p.add_type(Kind::Hex, 2) {
                        puts(out, "od: too many output types (limit 16)\n");
                        return None;
                    }
                }
                b's' => {
                    if !p.add_type(Kind::Signed, 2) {
                        puts(out, "od: too many output types (limit 16)\n");
                        return None;
                    }
                }
                b'i' => {
                    if !p.add_type(Kind::Signed, 4) {
                        puts(out, "od: too many output types (limit 16)\n");
                        return None;
                    }
                }
                b'l' => {
                    if !p.add_type(Kind::Signed, 8) {
                        puts(out, "od: too many output types (limit 16)\n");
                        return None;
                    }
                }
                b'o' => {
                    if !p.add_type(Kind::Octal, 2) {
                        puts(out, "od: too many output types (limit 16)\n");
                        return None;
                    }
                }
                b'x' => {
                    if !p.add_type(Kind::Hex, 2) {
                        puts(out, "od: too many output types (limit 16)\n");
                        return None;
                    }
                }
                b'a' => {
                    if !p.add_type(Kind::Named, 1) {
                        puts(out, "od: too many output types (limit 16)\n");
                        return None;
                    }
                }
                b'A' | b'j' | b'N' | b't' | b'S' => {
                    p.modern = true;
                    let val: &[u8];
                    if j < a.len() {
                        val = &a[j..];
                        j = a.len();
                    } else {
                        if i >= cmd.argc {
                            short_needs_arg(out, c);
                            return None;
                        }
                        val = cmd.argv[i];
                        i += 1;
                    }
                    if c == b'A' {
                        if !set_radix(&mut p, val, out) {
                            return None;
                        }
                    } else if c == b'j' {
                        match parse_count(val) {
                            Some(v) => p.skip = v,
                            None => {
                                puts(out, "od: invalid -j argument '");
                                putb(out, val);
                                puts(out, "'\n");
                                return None;
                            }
                        }
                    } else if c == b'N' {
                        match parse_count(val) {
                            Some(v) => p.limit = Some(v),
                            None => {
                                puts(out, "od: invalid -N argument '");
                                putb(out, val);
                                puts(out, "'\n");
                                return None;
                            }
                        }
                    } else if c == b'S' {
                        match parse_string_min(val, false, out) {
                            Some(v) => p.strings_min = Some(v),
                            None => return None,
                        }
                    } else if !parse_type_arg(val, &mut p, out) {
                        return None;
                    }
                }
                b'w' => {
                    p.modern = true;
                    if j < a.len() {
                        let rest = &a[j..];
                        j = a.len();
                        match parse_count(rest) {
                            Some(0) => p.width = 0,
                            Some(v) if v <= MAX_WIDTH as u64 => p.width = v as usize,
                            Some(_) => {
                                puts(out, "od: width too large (limit 4096)\n");
                                return None;
                            }
                            None => {
                                puts(out, "od: invalid width '");
                                putb(out, rest);
                                puts(out, "'\n");
                                return None;
                            }
                        }
                    } else {
                        p.width = OPTIONAL_WIDTH;
                    }
                }
                _ => {
                    bad_short(out, c);
                    return None;
                }
            }
        }
    }
    if p.strings_min.is_some() {
        if p.ntypes > 0 {
            puts(out, "od: no type may be specified when dumping strings\n");
            return None;
        }
    }
    if !p.help && !p.version && (!p.modern || p.traditional) {
        let n_files = p.nops;
        let mut new_nops = n_files;
        let mut keep_op0 = false;
        if n_files == 1 {
            let op0 = cmd.argv[p.ops[0]];
            if p.traditional || op0.first() == Some(&b'+') {
                if let Some(o1) = parse_old_offset(op0) {
                    p.skip = o1;
                    new_nops = 0;
                }
            }
        } else if n_files == 2 {
            let op0 = cmd.argv[p.ops[0]];
            let op1 = cmd.argv[p.ops[1]];
            let looks = p.traditional
                || op1.first() == Some(&b'+')
                || matches!(op1.first(), Some(b'0'..=b'9'));
            if looks {
                if let Some(o2) = parse_old_offset(op1) {
                    if p.traditional {
                        if let Some(o1) = parse_old_offset(op0) {
                            p.skip = o1;
                            p.pseudo_start = Some(o2);
                            new_nops = 0;
                        } else {
                            p.skip = o2;
                            keep_op0 = true;
                            new_nops = 1;
                        }
                    } else {
                        p.skip = o2;
                        keep_op0 = true;
                        new_nops = 1;
                    }
                }
            }
        } else if n_files == 3 && p.traditional {
            let op1 = cmd.argv[p.ops[1]];
            let op2 = cmd.argv[p.ops[2]];
            if let (Some(o1), Some(o2)) = (parse_old_offset(op1), parse_old_offset(op2)) {
                p.skip = o1;
                p.pseudo_start = Some(o2);
                keep_op0 = true;
                new_nops = 1;
            }
        }
        if p.traditional && new_nops > 1 {
            puts(out, "od: extra operand '");
            putb(out, cmd.argv[p.ops[1]]);
            puts(out, "'\nod: compatibility mode supports at most one file\n");
            try_help(out);
            return None;
        }
        if new_nops != p.nops {
            if keep_op0 && new_nops == 1 {
                p.ops[0] = p.ops[0];
            }
            p.nops = new_nops;
        }
    }
    if let Some(ps) = p.pseudo_start {
        if p.radix == Radix::None {
            p.radix = Radix::Oct;
            p.addr_style = AddrStyle::Paren;
        } else {
            p.addr_style = AddrStyle::Label;
        }
        p.pseudo_offset = ps.wrapping_sub(p.skip);
    }
    if p.ntypes == 0 {
        p.add_type(Kind::Octal, 2);
    }
    Some(p)
}

/* ---- formatting -------------------------------------------------------- */

#[derive(Clone, Copy)]
struct Repr {
    buf: [u8; 32],
    len: usize,
}

impl Repr {
    fn bytes(&self) -> &[u8] {
        &self.buf[..self.len]
    }
}

fn fmt_uint(mut v: u64, base: u64, min_digits: usize, out: &mut [u8; 32]) -> Repr {
    const DIGITS: &[u8; 16] = b"0123456789abcdef";
    let mut tmp = [0u8; 32];
    let mut n = 0usize;
    if v == 0 {
        tmp[0] = b'0';
        n = 1;
    } else {
        while v > 0 {
            tmp[n] = DIGITS[(v % base) as usize];
            v /= base;
            n += 1;
        }
    }
    let width = min_digits.max(n);
    let mut r = Repr { buf: [0u8; 32], len: width };
    let pad = width - n;
    let mut i = 0usize;
    while i < pad {
        out[i] = b'0';
        i += 1;
    }
    while n > 0 {
        n -= 1;
        out[i] = tmp[n];
        i += 1;
    }
    r.buf[..width].copy_from_slice(&out[..width]);
    r
}

fn fmt_uint_buf(v: u64, base: u64, min_digits: usize) -> Repr {
    let mut tmp = [0u8; 32];
    let r = fmt_uint(v, base, min_digits, &mut tmp);
    r
}

fn fmt_signed(v: i64) -> Repr {
    let neg = v < 0;
    let mag = v.unsigned_abs();
    let mut tmp = [0u8; 32];
    let u = fmt_uint(mag, 10, 1, &mut tmp);
    let mut r = Repr { buf: [0u8; 32], len: 0 };
    let mut at = 0usize;
    if neg {
        r.buf[0] = b'-';
        at = 1;
    }
    r.buf[at..at + u.len].copy_from_slice(u.bytes());
    r.len = at + u.len;
    r
}

fn fmt_addr(off: u64, radix: Radix) -> Repr {
    match radix {
        Radix::Oct => fmt_uint_buf(off, 8, 7),
        Radix::Dec => fmt_uint_buf(off, 10, 7),
        Radix::Hex => fmt_uint_buf(off, 16, 6),
        Radix::None => Repr { buf: [0u8; 32], len: 0 },
    }
}

fn fmt_addr_plan(off: u64, radix: Radix, style: AddrStyle, pseudo: u64) -> Repr {
    match style {
        AddrStyle::Std => fmt_addr(off, radix),
        AddrStyle::None => Repr { buf: [0u8; 32], len: 0 },
        AddrStyle::Paren => {
            let a = fmt_addr(off, radix);
            let mut r = Repr { buf: [0u8; 32], len: 0 };
            r.buf[r.len] = b'(';
            r.len += 1;
            r.buf[r.len..r.len + a.len].copy_from_slice(a.bytes());
            r.len += a.len;
            r.buf[r.len] = b')';
            r.len += 1;
            r
        }
        AddrStyle::Label => {
            let a = fmt_addr(off, radix);
            let b = fmt_addr(off.wrapping_add(pseudo), radix);
            let mut r = Repr { buf: [0u8; 32], len: 0 };
            r.buf[r.len..r.len + a.len].copy_from_slice(a.bytes());
            r.len += a.len;
            r.buf[r.len] = b' ';
            r.len += 1;
            r.buf[r.len] = b'(';
            r.len += 1;
            r.buf[r.len..r.len + b.len].copy_from_slice(b.bytes());
            r.len += b.len;
            r.buf[r.len] = b')';
            r.len += 1;
            r
        }
    }
}

fn octal3(b: u8) -> Repr {
    fmt_uint_buf(b as u64, 8, 3)
}

fn named_repr(b: u8) -> Repr {
    let b = b & 0x7f;
    const NAMES: [&[u8]; 32] = [
        b"nul", b"soh", b"stx", b"etx", b"eot", b"enq", b"ack", b"bel",
        b"bs", b"ht", b"nl", b"vt", b"ff", b"cr", b"so", b"si",
        b"dle", b"dc1", b"dc2", b"dc3", b"dc4", b"nak", b"syn", b"etb",
        b"can", b"em", b"sub", b"esc", b"fs", b"gs", b"rs", b"us",
    ];
    let mut r = Repr { buf: [0u8; 32], len: 0 };
    if b < 32 {
        let s = NAMES[b as usize];
        r.buf[..s.len()].copy_from_slice(s);
        r.len = s.len();
    } else if b == 32 {
        r.buf[..2].copy_from_slice(b"sp");
        r.len = 2;
    } else if b < 127 {
        r.buf[0] = b;
        r.len = 1;
    } else if b == 127 {
        r.buf[..3].copy_from_slice(b"del");
        r.len = 3;
    } else {
        let o = octal3(b);
        r.buf[..o.len].copy_from_slice(o.bytes());
        r.len = o.len;
    }
    r
}

fn char_repr(b: u8) -> Repr {
    let esc: &[u8] = match b {
        0 => b"\\0",
        7 => b"\\a",
        8 => b"\\b",
        9 => b"\\t",
        10 => b"\\n",
        11 => b"\\v",
        12 => b"\\f",
        13 => b"\\r",
        _ => b"",
    };
    if !esc.is_empty() {
        let mut r = Repr { buf: [0u8; 32], len: 0 };
        r.buf[..esc.len()].copy_from_slice(esc);
        r.len = esc.len();
        return r;
    }
    if (0x20..=0x7e).contains(&b) {
        let mut r = Repr { buf: [0u8; 32], len: 0 };
        r.buf[0] = b;
        r.len = 1;
        return r;
    }
    octal3(b)
}

struct FmtBuf {
    buf: [u8; 64],
    len: usize,
}

impl FmtBuf {
    fn new() -> FmtBuf {
        FmtBuf { buf: [0u8; 64], len: 0 }
    }
}

impl core::fmt::Write for FmtBuf {
    fn write_str(&mut self, s: &str) -> core::fmt::Result {
        for &c in s.as_bytes() {
            if self.len < self.buf.len() {
                self.buf[self.len] = c;
                self.len += 1;
            }
        }
        Ok(())
    }
}

fn exp_to_g(src: &[u8], prec: usize, out: &mut [u8; 32]) -> usize {
    let mut sign = false;
    let mut sp = 0usize;
    if sp < src.len() && src[sp] == b'-' {
        sign = true;
        sp += 1;
    }
    let mut epos = src.len();
    let mut ii = sp;
    while ii < src.len() {
        if src[ii] == b'e' || src[ii] == b'E' {
            epos = ii;
            break;
        }
        ii += 1;
    }
    let mut exp: i32 = 0;
    let mut eneg = false;
    let mut ep = epos + 1;
    if ep < src.len() && (src[ep] == b'+' || src[ep] == b'-') {
        eneg = src[ep] == b'-';
        ep += 1;
    }
    while ep < src.len() {
        if src[ep] >= b'0' && src[ep] <= b'9' {
            exp = exp * 10 + (src[ep] - b'0') as i32;
        }
        ep += 1;
    }
    if eneg {
        exp = -exp;
    }
    let mut digits = [0u8; 64];
    let mut n = 0usize;
    let mut k = sp;
    while k < epos {
        if src[k] != b'.' {
            digits[n] = src[k];
            n += 1;
        }
        k += 1;
    }
    while n < prec && n < digits.len() {
        digits[n] = b'0';
        n += 1;
    }
    let mut o = 0usize;
    if sign {
        out[o] = b'-';
        o += 1;
    }
    let p = prec as i32;
    if exp < -4 || exp >= p {
        out[o] = digits[0];
        o += 1;
        let mut end = n;
        while end > 1 && digits[end - 1] == b'0' {
            end -= 1;
        }
        if end > 1 {
            out[o] = b'.';
            o += 1;
            let mut j = 1usize;
            while j < end {
                out[o] = digits[j];
                o += 1;
                j += 1;
            }
        }
        out[o] = b'e';
        o += 1;
        if exp < 0 {
            out[o] = b'-';
            o += 1;
        } else {
            out[o] = b'+';
            o += 1;
        }
        let ae = if exp < 0 { -exp } else { exp };
        if ae < 10 {
            out[o] = b'0';
            o += 1;
            out[o] = b'0' + ae as u8;
            o += 1;
        } else if ae < 100 {
            out[o] = b'0' + (ae / 10) as u8;
            o += 1;
            out[o] = b'0' + (ae % 10) as u8;
            o += 1;
        } else {
            let mut db = [0u8; 32];
            let dn = fmt_uint(ae as u64, 10, 1, &mut db).len;
            let mut j = 0usize;
            while j < dn {
                out[o] = db[j];
                o += 1;
                j += 1;
            }
        }
    } else if exp >= 0 {
        let ip = exp as usize + 1;
        let mut j = 0usize;
        while j < ip {
            out[o] = if j < n { digits[j] } else { b'0' };
            o += 1;
            j += 1;
        }
        let mut end = n;
        while end > ip && digits[end - 1] == b'0' {
            end -= 1;
        }
        if end > ip {
            out[o] = b'.';
            o += 1;
            let mut q = ip;
            while q < end {
                out[o] = digits[q];
                o += 1;
                q += 1;
            }
        }
    } else {
        out[o] = b'0';
        o += 1;
        out[o] = b'.';
        o += 1;
        let zeros = (-exp - 1) as usize;
        let mut j = 0usize;
        while j < zeros {
            out[o] = b'0';
            o += 1;
            j += 1;
        }
        let mut end = n;
        while end > 0 && digits[end - 1] == b'0' {
            end -= 1;
        }
        let mut q = 0usize;
        while q < end {
            out[o] = digits[q];
            o += 1;
            q += 1;
        }
    }
    o
}

fn copy_repr(out: &[u8; 32], n: usize) -> Repr {
    let mut r = Repr { buf: [0u8; 32], len: n };
    r.buf[..n].copy_from_slice(&out[..n]);
    r
}

fn ftoastr32(bits: u32) -> Repr {
    let x = f32::from_bits(bits);
    if x.is_nan() {
        let s: &[u8] = if (bits >> 31) != 0 { b"-nan" } else { b"nan" };
        let mut r = Repr { buf: [0u8; 32], len: s.len() };
        r.buf[..s.len()].copy_from_slice(s);
        return r;
    }
    if x.is_infinite() {
        let s: &[u8] = if x.is_sign_negative() { b"-inf" } else { b"inf" };
        let mut r = Repr { buf: [0u8; 32], len: s.len() };
        r.buf[..s.len()].copy_from_slice(s);
        return r;
    }
    let abs = if x.is_sign_negative() { -x } else { x };
    let mut prec: usize = if abs < f32::MIN_POSITIVE { 1 } else { 6 };
    let mut tmp = FmtBuf::new();
    let mut out = [0u8; 32];
    loop {
        tmp.len = 0;
        let _ = write!(&mut tmp, "{:.*e}", prec - 1, x);
        let n = exp_to_g(&tmp.buf[..tmp.len], prec, &mut out);
        if prec >= 9 {
            return copy_repr(&out, n);
        }
        let s = unsafe { core::str::from_utf8_unchecked(&out[..n]) };
        let ok = match s.parse::<f32>() {
            Ok(y) => y.to_bits() == bits,
            Err(_) => false,
        };
        if ok {
            return copy_repr(&out, n);
        }
        prec += 1;
    }
}

fn ftoastr64(bits: u64) -> Repr {
    let x = f64::from_bits(bits);
    if x.is_nan() {
        let s: &[u8] = if (bits >> 63) != 0 { b"-nan" } else { b"nan" };
        let mut r = Repr { buf: [0u8; 32], len: s.len() };
        r.buf[..s.len()].copy_from_slice(s);
        return r;
    }
    if x.is_infinite() {
        let s: &[u8] = if x.is_sign_negative() { b"-inf" } else { b"inf" };
        let mut r = Repr { buf: [0u8; 32], len: s.len() };
        r.buf[..s.len()].copy_from_slice(s);
        return r;
    }
    let abs = if x.is_sign_negative() { -x } else { x };
    let mut prec: usize = if abs < f64::MIN_POSITIVE { 1 } else { 15 };
    let mut tmp = FmtBuf::new();
    let mut out = [0u8; 32];
    loop {
        tmp.len = 0;
        let _ = write!(&mut tmp, "{:.*e}", prec - 1, x);
        let n = exp_to_g(&tmp.buf[..tmp.len], prec, &mut out);
        if prec >= 17 {
            return copy_repr(&out, n);
        }
        let s = unsafe { core::str::from_utf8_unchecked(&out[..n]) };
        let ok = match s.parse::<f64>() {
            Ok(y) => y.to_bits() == bits,
            Err(_) => false,
        };
        if ok {
            return copy_repr(&out, n);
        }
        prec += 1;
    }
}

fn pow10_u128(n: usize) -> u128 {
    let mut v = 1u128;
    let mut i = 0usize;
    while i < n {
        v *= 10;
        i += 1;
    }
    v
}

fn digits_to_u128(d: &[u8]) -> u128 {
    let mut v = 0u128;
    let mut i = 0usize;
    while i < d.len() {
        v = v * 10 + (d[i] - b'0') as u128;
        i += 1;
    }
    v
}

fn copy_str_repr(s: &[u8]) -> Repr {
    let mut r = Repr { buf: [0u8; 32], len: s.len() };
    r.buf[..s.len()].copy_from_slice(s);
    r
}

/* Multiply a fixed-point significand by 5 or 1/5 and scale by 2^exp2.
 * Keeping ~122 significant bits gives far more precision than the 24
 * decimal digits and the 30-bit round-trip guard need. */
fn scale_fixed(mut v: u128, mut exp2: i64, k5: i64, frac: u32) -> Option<u128> {
    let steps = if k5 < 0 { -k5 } else { k5 };
    let mut i = 0i64;
    if k5 > 0 {
        while i < steps {
            let bl = 128 - v.leading_zeros();
            if bl > 122 {
                let sh = bl - 122;
                let half = 1u128 << (sh - 1);
                v = (v + half) >> sh;
                exp2 += sh as i64;
            }
            v = v.checked_mul(5)?;
            i += 1;
        }
    } else if k5 < 0 {
        while i < steps {
            let bl = 128 - v.leading_zeros();
            if bl < 119 {
                let sh = (122 - bl) as u32;
                v <<= sh;
                exp2 -= sh as i64;
            }
            let q = v / 5;
            let r = v % 5;
            v = q + if r >= 3 { 1 } else { 0 };
            i += 1;
        }
    }
    let e = exp2 + frac as i64;
    if e >= 0 {
        let sh = e as u32;
        if sh > 127 || v.leading_zeros() < sh {
            return None;
        }
        Some(v << sh)
    } else {
        let sh = (-e) as u32;
        if sh >= 128 {
            return Some(0);
        }
        if sh == 0 {
            return Some(v);
        }
        let q = v >> sh;
        let rem = v & ((1u128 << sh) - 1);
        let half = 1u128 << (sh - 1);
        Some(q + if rem >= half { 1 } else { 0 })
    }
}

fn round_to_ld80(c: u128, e10: i64, exp: u16, m: u64) -> bool {
    let p: i64 = if exp == 0 { -16445 } else { exp as i64 - 16383 - 63 };
    let power_two = exp != 0 && m == (1u64 << 63);
    let v2 = (m as u128) * 4;
    let lo = if power_two { v2 - 1 } else { v2 - 2 };
    let hi = v2 + 2;
    let frac = 30u32;
    let n = match scale_fixed(c, e10 + 2 - p, e10, frac) {
        Some(v) => v,
        None => return false,
    };
    let lo_s = lo << frac;
    let hi_s = hi << frac;
    let margin = 2u128;
    n > lo_s + margin && n < hi_s - margin
}

fn ftoastr_ld80(raw: &[u8; 16]) -> Repr {
    let mut m = 0u64;
    let mut i = 0usize;
    while i < 8 {
        m |= (raw[i] as u64) << (i * 8);
        i += 1;
    }
    let ew = (raw[8] as u16) | ((raw[9] as u16) << 8);
    let sign = (ew & 0x8000) != 0;
    let exp = ew & 0x7fff;
    if exp == 0x7fff {
        let is_nan = (m & 0x7fff_ffff_ffff_ffff) != 0;
        return copy_str_repr(match (is_nan, sign) {
            (true, false) => b"nan",
            (true, true) => b"-nan",
            (false, false) => b"inf",
            (false, true) => b"-inf",
        });
    }
    if m == 0 {
        return copy_str_repr(if sign { b"-0" } else { b"0" });
    }
    /* x87 pseudo-denormal / unnormal encodings have no integer bit and
       glibc's printf renders them as NaN. */
    if exp != 0 && (m >> 63) == 0 {
        return copy_str_repr(if sign { b"-nan" } else { b"nan" });
    }
    let p: i64 = if exp == 0 { -16445 } else { exp as i64 - 16383 - 63 };
    let bl = 64 - m.leading_zeros() as i64;
    let b = (bl - 1) + p;
    /* floor(log10(2) * 2^32) = 1292913986 */
    let mut de = (b * 1292913986i64) >> 32;
    let ten23 = 100_000_000_000_000_000_000_000u128;
    let ten24 = ten23 * 10;
    let mut tries = 0usize;
    let n = loop {
        let k = 23 - de;
        let v = match scale_fixed(m as u128, p + k, k, 0) {
            Some(v) => v,
            None => return copy_str_repr(if sign { b"-nan" } else { b"nan" }),
        };
        if v < ten23 {
            de -= 1;
        } else if v >= ten24 {
            de += 1;
        } else {
            break v;
        }
        tries += 1;
        if tries > 6 {
            return copy_str_repr(if sign { b"-nan" } else { b"nan" });
        }
    };
    let mut db = [0u8; 24];
    let mut vv = n;
    let mut pos = 24usize;
    while pos > 0 {
        pos -= 1;
        db[pos] = b'0' + (vv % 10) as u8;
        vv /= 10;
    }
    let mut l = 1usize;
    while l <= 21 {
        let pref = digits_to_u128(&db[..l]);
        let nd = db[l];
        let mut tail = false;
        let mut tj = l + 1;
        while tj < 24 {
            if db[tj] != b'0' {
                tail = true;
                break;
            }
            tj += 1;
        }
        let up = nd > b'5' || (nd == b'5' && (tail || (pref & 1) != 0));
        let mut c = pref + if up { 1 } else { 0 };
        let mut dde = de;
        if c >= pow10_u128(l) {
            c /= 10;
            dde += 1;
        }
        if round_to_ld80(c, dde - (l as i64 - 1), exp, m) {
            let mut cdig = [0u8; 24];
            let mut cv = c;
            let mut cp = l;
            while cp > 0 {
                cp -= 1;
                cdig[cp] = b'0' + (cv % 10) as u8;
                cv /= 10;
            }
            let mut sl = l;
            while sl > 1 && cdig[sl - 1] == b'0' {
                sl -= 1;
            }
            let sig = &cdig[..sl];
            let mut out = [0u8; 32];
            let mut o = 0usize;
            if sign {
                out[o] = b'-';
                o += 1;
            }
            let threshold = if l > 18 { l } else { 18 };
            if dde < -4 || dde >= threshold as i64 {
                out[o] = sig[0];
                o += 1;
                if sl > 1 {
                    out[o] = b'.';
                    o += 1;
                    let mut k = 1usize;
                    while k < sl {
                        out[o] = sig[k];
                        o += 1;
                        k += 1;
                    }
                }
                out[o] = b'e';
                o += 1;
                if dde < 0 {
                    out[o] = b'-';
                    o += 1;
                } else {
                    out[o] = b'+';
                    o += 1;
                }
                let ae = if dde < 0 { -dde } else { dde } as u64;
                let mut eb = [0u8; 16];
                let mut en = 16usize;
                let mut ev = ae;
                loop {
                    en -= 1;
                    eb[en] = b'0' + (ev % 10) as u8;
                    ev /= 10;
                    if ev == 0 {
                        break;
                    }
                }
                let mut edig = 16 - en;
                if edig < 2 {
                    out[o] = b'0';
                    o += 1;
                    edig = 1;
                }
                let mut k = 16 - edig;
                while k < 16 {
                    out[o] = eb[k];
                    o += 1;
                    k += 1;
                }
            } else if dde >= 0 {
                let int_len = dde as usize + 1;
                if int_len <= sl {
                    let mut k = 0usize;
                    while k < int_len {
                        out[o] = sig[k];
                        o += 1;
                        k += 1;
                    }
                    if sl > int_len {
                        out[o] = b'.';
                        o += 1;
                        while k < sl {
                            out[o] = sig[k];
                            o += 1;
                            k += 1;
                        }
                    }
                } else {
                    let mut k = 0usize;
                    while k < sl {
                        out[o] = sig[k];
                        o += 1;
                        k += 1;
                    }
                    let mut z = sl;
                    while z < int_len {
                        out[o] = b'0';
                        o += 1;
                        z += 1;
                    }
                }
            } else {
                out[o] = b'0';
                o += 1;
                out[o] = b'.';
                o += 1;
                let zc = (-dde - 1) as usize;
                let mut z = 0usize;
                while z < zc {
                    out[o] = b'0';
                    o += 1;
                    z += 1;
                }
                let mut k = 0usize;
                while k < sl {
                    out[o] = sig[k];
                    o += 1;
                    k += 1;
                }
            }
            return copy_repr(&out, o);
        }
        l += 1;
    }
    copy_str_repr(if sign { b"-nan" } else { b"nan" })
}

fn load_value(block: &[u8], start: usize, size: usize, swap: bool) -> u64 {
    let mut v = 0u64;
    let mut k = 0usize;
    while k < size {
        let at = if swap { start + size - 1 - k } else { start + k };
        let b = if at < block.len() { block[at] } else { 0 };
        v |= (b as u64) << (k * 8);
        k += 1;
    }
    v
}

fn value_repr(t: &TypeSpec, block: &[u8], start: usize, swap: bool) -> Repr {
    let swap = swap && t.size > 1;
    match t.kind {
        Kind::Named => named_repr(if start < block.len() { block[start] } else { 0 }),
        Kind::Char => char_repr(if start < block.len() { block[start] } else { 0 }),
        Kind::Signed => {
            let u = load_value(block, start, t.size, swap);
            let s: i64 = match t.size {
                1 => (u as u8 as i8) as i64,
                2 => (u as u16 as i16) as i64,
                4 => (u as u32 as i32) as i64,
                _ => u as i64,
            };
            fmt_signed(s)
        }
        Kind::Unsigned => fmt_uint_buf(load_value(block, start, t.size, swap), 10, 1),
        Kind::Octal => {
            let digits = match t.size {
                1 => 3,
                2 => 6,
                4 => 11,
                _ => 22,
            };
            fmt_uint_buf(load_value(block, start, t.size, swap), 8, digits)
        }
        Kind::Hex => fmt_uint_buf(load_value(block, start, t.size, swap), 16, t.size * 2),
        Kind::Float => {
            if t.size == 16 {
                let mut raw = [0u8; 16];
                let mut k = 0usize;
                while k < 16 {
                    let at = if swap { start + 15 - k } else { start + k };
                    raw[k] = if at < block.len() { block[at] } else { 0 };
                    k += 1;
                }
                ftoastr_ld80(&raw)
            } else {
                let v = load_value(block, start, t.size, swap);
                if t.size == 4 {
                    ftoastr32(v as u32)
                } else {
                    ftoastr64(v)
                }
            }
        }
    }
}

fn write_spaces(out: &mut dyn Sink, mut n: usize) {
    const SP: [u8; 16] = *b"                ";
    while n > 0 {
        let k = n.min(SP.len());
        out.write(&SP[..k]);
        n -= k;
    }
}

/* ---- input stream across operands -------------------------------------- */

struct SourceState {
    ops: [usize; MAX_ARGS],
    nops: usize,
    idx: usize,
    cur_fd: Option<u64>,
    stdin_active: bool,
    had_readable: bool,
    rc: i32,
}

impl SourceState {
    fn new(p: &Plan) -> SourceState {
        let mut s = SourceState {
            ops: [0; MAX_ARGS],
            nops: p.nops,
            idx: 0,
            cur_fd: None,
            stdin_active: false,
            had_readable: false,
            rc: 0,
        };
        let mut k = 0usize;
        while k < p.nops {
            s.ops[k] = p.ops[k];
            k += 1;
        }
        if s.nops == 0 {
            /* default stdin */
            s.ops[0] = usize::MAX;
            s.nops = 1;
        }
        s
    }
}

fn read_more(
    st: &mut SourceState,
    cmd: &Cmd,
    shell: &mut Shell,
    stdin: &mut Stdin,
    out: &mut dyn Sink,
    buf: &mut [u8],
) -> usize {
    loop {
        if let Some(fd) = st.cur_fd {
            let r = fs::read(fd, buf);
            if r > 0 {
                return r as usize;
            }
            if r < 0 {
                /* Name is not retained with the fd; caller still gets a clear
                   read-error diagnostic and continues with the next source. */
                puts(out, "od: read error: Input/output error\n");
                st.rc = 1;
            }
            fs::close(fd);
            st.cur_fd = None;
            st.idx += 1;
            continue;
        }
        if st.stdin_active {
            let n = stdin.read(buf);
            if n > 0 {
                return n;
            }
            st.stdin_active = false;
            st.idx += 1;
            continue;
        }
        if st.idx >= st.nops {
            return 0;
        }
        let op = st.ops[st.idx];
        let name: &[u8] = if op == usize::MAX { b"-" } else { cmd.argv[op] };
        if name == b"-" {
            st.stdin_active = true;
            st.had_readable = true;
            continue;
        }
        if name.is_empty() {
            puts(out, "od: '': No such file or directory\n");
            st.rc = 1;
            st.idx += 1;
            continue;
        }
        let mut abs = [0u8; PATH_MAX];
        let an = shell.abs_path(name, &mut abs);
        if an == 0 {
            puts(out, "od: ");
            putb(out, name);
            puts(out, ": Invalid argument\n");
            st.rc = 1;
            st.idx += 1;
            continue;
        }
        let ap = to_str(&abs[..an]);
        match fs::stat(ap) {
            None => {
                puts(out, "od: ");
                putb(out, name);
                puts(out, ": No such file or directory\n");
                st.rc = 1;
                st.idx += 1;
                continue;
            }
            Some(v) if v.mode == fs::MODE_DIR => {
                puts(out, "od: ");
                putb(out, name);
                puts(out, ": read error: Is a directory\n");
                st.rc = 1;
                st.had_readable = true;
                st.idx += 1;
                continue;
            }
            Some(_) => {}
        }
        match fs::open(ap, false) {
            Some(fd) => {
                st.cur_fd = Some(fd);
                st.had_readable = true;
            }
            None => {
                puts(out, "od: ");
                putb(out, name);
                puts(out, ": Permission denied\n");
                st.rc = 1;
                st.idx += 1;
            }
        }
    }
}

fn is_print_ascii(c: u8) -> bool {
    c >= 0x20 && c <= 0x7e
}

struct ByteReader<'a, 'c> {
    st: &'a mut SourceState,
    cmd: &'a Cmd<'c>,
    shell: &'a mut Shell,
    stdin: &'a mut Stdin,
    buf: [u8; fs::IO_MAX],
    pos: usize,
    len: usize,
    remaining: Option<u64>,
}

impl<'a, 'c> ByteReader<'a, 'c> {
    fn new(
        st: &'a mut SourceState,
        cmd: &'a Cmd<'c>,
        shell: &'a mut Shell,
        stdin: &'a mut Stdin,
        remaining: Option<u64>,
    ) -> ByteReader<'a, 'c> {
        ByteReader {
            st,
            cmd,
            shell,
            stdin,
            buf: [0u8; fs::IO_MAX],
            pos: 0,
            len: 0,
            remaining,
        }
    }

    fn next(&mut self, out: &mut dyn Sink) -> Option<u8> {
        if let Some(rem) = self.remaining {
            if rem == 0 {
                return None;
            }
        }
        if self.pos >= self.len {
            let want = match self.remaining {
                Some(rem) => rem.min(self.buf.len() as u64) as usize,
                None => self.buf.len(),
            };
            if want == 0 {
                return None;
            }
            let n = read_more(
                self.st,
                self.cmd,
                self.shell,
                self.stdin,
                out,
                &mut self.buf[..want],
            );
            if n == 0 {
                return None;
            }
            self.pos = 0;
            self.len = n;
        }
        let b = self.buf[self.pos];
        self.pos += 1;
        if let Some(rem) = self.remaining {
            self.remaining = Some(rem - 1);
        }
        Some(b)
    }
}

fn write_string_bytes(out: &mut dyn Sink, buf: *const u8, len: usize) {
    let mut i = 0usize;
    while i < len {
        let c = unsafe { *buf.add(i) };
        match c {
            0x07 => puts(out, "\\a"),
            0x08 => puts(out, "\\b"),
            0x0c => puts(out, "\\f"),
            0x0a => puts(out, "\\n"),
            0x0d => puts(out, "\\r"),
            0x09 => puts(out, "\\t"),
            0x0b => puts(out, "\\v"),
            _ => out.write(&[c]),
        }
        i += 1;
    }
}

fn dump_strings(
    st: &mut SourceState,
    cmd: &Cmd<'_>,
    shell: &mut Shell,
    stdin: &mut Stdin,
    out: &mut dyn Sink,
    plan: &Plan,
    min: u64,
) -> i32 {
    let mut r = ByteReader::new(st, cmd, shell, stdin, plan.limit);
    let mut address = plan.skip;
    let limit_end = plan.limit.map(|l| plan.skip.wrapping_add(l));
    let buf = STRBUF.0.get() as *mut u8;

    'outer: loop {
        if let Some(end) = limit_end {
            if end < min || end.wrapping_sub(min) <= address {
                break;
            }
        }
        'tryline: loop {
            if let Some(end) = limit_end {
                if end < min || end.wrapping_sub(min) <= address {
                    break 'outer;
                }
            }
            let mut overflow = false;
            let mut i = 0u64;
            while i < min {
                let c = match r.next(out) {
                    Some(c) => c,
                    None => break 'outer,
                };
                address = address.wrapping_add(1);
                if !is_print_ascii(c) {
                    continue 'tryline;
                }
                if i < STRBUF_MAX as u64 {
                    unsafe {
                        *buf.add(i as usize) = c;
                    }
                } else {
                    overflow = true;
                }
                i += 1;
            }
            let mut len = i;
            loop {
                if let Some(end) = limit_end {
                    if address >= end {
                        break;
                    }
                }
                let c = match r.next(out) {
                    Some(c) => c,
                    None => break 'outer,
                };
                address = address.wrapping_add(1);
                if c == 0 {
                    break;
                }
                if !is_print_ascii(c) {
                    continue 'tryline;
                }
                if len < STRBUF_MAX as u64 {
                    unsafe {
                        *buf.add(len as usize) = c;
                    }
                } else {
                    overflow = true;
                }
                len += 1;
            }
            if overflow {
                puts(out, "od: string too long (limit 65536 bytes)\n");
                r.st.rc = 1;
                break 'outer;
            }
            let start = address.wrapping_sub(len).wrapping_sub(1);
            if plan.addr_style != AddrStyle::None {
                let a = fmt_addr_plan(start, plan.radix, plan.addr_style, plan.pseudo_offset);
                out.write(a.bytes());
                out.write(b" ");
            }
            write_string_bytes(out, buf as *const u8, len as usize);
            puts(out, "\n");
            break 'tryline;
        }
    }
    if let Some(fd) = r.st.cur_fd {
        fs::close(fd);
    }
    r.st.rc
}

fn addr_len(off: u64, radix: Radix) -> usize {
    fmt_addr(off, radix).len
}

pub(super) fn cmd_od(
    shell: &mut Shell,
    cmd: &Cmd,
    stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    let plan = match parse_opts(cmd, out) {
        Some(p) => p,
        None => return 1,
    };
    if plan.help {
        out.write(OD_HELP);
        return 0;
    }
    if plan.version {
        puts(out, "od (Novus OS nsh) 1.0\n");
        return 0;
    }
    let mut src = SourceState::new(&plan);

    /* Skip bytes across the combined input stream. */
    let mut skip_left = plan.skip;
    let mut skipbuf = [0u8; fs::IO_MAX];
    while skip_left > 0 {
        let want = skip_left.min(skipbuf.len() as u64) as usize;
        let n = read_more(&mut src, cmd, shell, stdin, out, &mut skipbuf[..want]);
        if n == 0 {
            puts(out, "od: cannot skip past end of combined input\n");
            if src.cur_fd.is_none() {
                return 1;
            }
            return 1;
        }
        skip_left -= n as u64;
    }
    if let Some(min) = plan.strings_min {
        return dump_strings(&mut src, cmd, shell, stdin, out, &plan, min);
    }

    let mut width = plan.width;
    let mut max_size = 1usize;
    let mut wi = 0usize;
    while wi < plan.ntypes {
        if plan.types[wi].size > max_size {
            max_size = plan.types[wi].size;
        }
        wi += 1;
    }
    if width == 0 || width % max_size != 0 {
        let mut fixed = (width / max_size) * max_size;
        if fixed == 0 {
            fixed = max_size;
        }
        puts(out, "od: warning: invalid width ");
        let mut wb = [0u8; 32];
        let wu = fmt_uint(width as u64, 10, 1, &mut wb);
        putb(out, wu.bytes());
        puts(out, "; using ");
        let fixedu = fmt_uint(fixed as u64, 10, 1, &mut wb);
        putb(out, fixedu.bytes());
        puts(out, " instead\n");
        width = fixed;
    }
    let mut vpb = [0usize; MAX_TYPES];
    let mut max_w = 0usize;
    let mut ti = 0usize;
    while ti < plan.ntypes {
        let t = plan.types[ti];
        let mut n = (width + t.size - 1) / t.size;
        if n == 0 {
            n = 1;
        }
        vpb[ti] = n;
        let raw = n * t.fw();
        if raw > max_w {
            max_w = raw;
        }
        ti += 1;
    }
    let mut padw = [0usize; MAX_TYPES];
    ti = 0;
    while ti < plan.ntypes {
        let field_w = plan.types[ti].fw() - 1;
        padw[ti] = max_w - field_w * vpb[ti];
        ti += 1;
    }

    if plan.limit == Some(0) {
        /* GNU od still opens the operands (and reports missing files) with
           -N0, then prints the initial address line. A zero-length read lets
           read_more walk the sources without consuming data. */
        let mut empty: [u8; 0] = [];
        let _ = read_more(&mut src, cmd, shell, stdin, out, &mut empty);
    }

    let mut offset = plan.skip;
    let mut remaining = plan.limit;
    let mut block = [0u8; MAX_WIDTH];
    let mut have_prev = false;
    let mut starred = false;
    let prev = PREV.0.get() as *mut u8;

    loop {
        if let Some(0) = remaining {
            break;
        }
        let want = if let Some(rem) = remaining {
            width.min(if rem > usize::MAX as u64 { usize::MAX } else { rem as usize })
        } else {
            width
        };
        let mut got = 0usize;
        while got < want {
            let n = read_more(&mut src, cmd, shell, stdin, out, &mut block[got..want]);
            if n == 0 {
                break;
            }
            got += n;
        }
        if got == 0 {
            break;
        }
        if let Some(rem) = remaining {
            remaining = Some(rem - got as u64);
        }
        if !plan.verbose && got == width && have_prev {
            let mut same = true;
            let mut k = 0usize;
            while k < got {
                let old = unsafe { *prev.add(k) };
                if old != block[k] {
                    same = false;
                    break;
                }
                k += 1;
            }
            if same {
                if !starred {
                    puts(out, "*\n");
                    starred = true;
                }
                offset += got as u64;
                continue;
            }
        }
        starred = false;
        ti = 0;
        while ti < plan.ntypes {
            let t = plan.types[ti];
            if plan.addr_style != AddrStyle::None {
                if ti == 0 {
                    let a = fmt_addr_plan(offset, plan.radix, plan.addr_style, plan.pseudo_offset);
                    out.write(a.bytes());
                } else {
                    write_spaces(out, addr_len(offset, plan.radix));
                }
            }
            let fields = vpb[ti];
            let field_w = t.fw() - 1;
            let pad = padw[ti];
            let nvals = (got + t.size - 1) / t.size;
            let mut vi = 0usize;
            while vi < nvals {
                let rem_k = pad * (fields - vi) / fields;
                let rem_next = pad * (fields - vi - 1) / fields;
                let cw = field_w + rem_k - rem_next;
                let r = value_repr(&t, &block[..got], vi * t.size, plan.swap);
                if cw > r.len {
                    write_spaces(out, cw - r.len);
                }
                out.write(r.bytes());
                vi += 1;
            }
            if t.trailer {
                let blank = fields.saturating_sub(nvals);
                let pad_blank = pad * blank / fields;
                write_spaces(out, blank * field_w + pad_blank);
                puts(out, "  >");
                let mut bk = 0usize;
                while bk < got {
                    let c = block[bk];
                    out.write(&[if is_print_ascii(c) { c } else { b'.' }]);
                    bk += 1;
                }
                puts(out, "<");
            }
            puts(out, "\n");
            ti += 1;
        }
        offset += got as u64;
        if got == width {
            have_prev = true;
            unsafe {
                core::ptr::copy_nonoverlapping(block.as_ptr(), prev, got);
            }
        } else {
            have_prev = false;
        }
    }

    if plan.addr_style != AddrStyle::None && src.had_readable {
        let a = fmt_addr_plan(offset, plan.radix, plan.addr_style, plan.pseudo_offset);
        out.write(a.bytes());
        puts(out, "\n");
    }
    /* Close a partially consumed source. */
    if let Some(fd) = src.cur_fd {
        fs::close(fd);
    }
    src.rc
}
