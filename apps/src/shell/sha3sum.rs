//! `sha3sum`: print or check SHA-3 (FIPS 202) message digests.
//!
//! Implements Keccak-f[1600] with the SHA-3 domain separator (0x06/0x80) for
//! SHA3-224, SHA3-256, SHA3-384 and SHA3-512, streamed in `fs::IO_MAX` chunks.
//! Default algorithm is SHA3-256 (`-a/--algorithm` selects the variant).
//! Output and verification accept the same classic, BSD-tag and `-z` forms as
//! the other checksum utilities, including `-c`, `--quiet`, `--status`,
//! `--strict`, `--warn` and `--ignore-missing`.

use super::csplit::{abs_raw_path, errno_text, lexical_path_error, PATH_TARGET_NO_CREATE};
use super::cut::put_filename;
use super::{to_str, Cmd, Sink, Shell, Stdin, MAX_ARGS, PATH_MAX};
use crate::fs;
use crate::sys::{SVC_EACCES, SVC_EIO, SVC_EISDIR, SVC_ENOENT};

const SHA3SUM_HELP: &str = r#"Usage: sha3sum [OPTION]... [FILE]...
Print or check SHA-3 (FIPS 202) checksums.

With no FILE, or when FILE is -, read standard input.

  -a, --algorithm=NAME  SHA3-224, SHA3-256 (default), SHA3-384 or SHA3-512
  -b, --binary          read in binary mode
  -c, --check           read checksums from the FILEs and check them
      --tag             create a BSD-style checksum
  -t, --text            read in text mode (default)
  -z, --zero            end each output line with NUL, not newline,
                        and disable file name escaping
      --ignore-missing  don't fail or report status for missing files
      --quiet           don't print OK for each successfully verified file
      --status          don't output anything, status code shows success
      --strict          exit non-zero for improperly formatted checksum lines
  -w, --warn            warn about improperly formatted checksum lines
      --help            display this help and exit
      --version         output version information and exit

The default mode is to print a line with checksum, a space, a character
indicating input mode ('*' for binary, ' ' for text), and name for each FILE.
"#;

fn puts(out: &mut dyn Sink, s: &str) {
    out.write(s.as_bytes());
}

fn putb(out: &mut dyn Sink, b: &[u8]) {
    out.write(b);
}

fn put_usize(out: &mut dyn Sink, mut n: usize) {
    let mut buf = [0u8; 20];
    let mut i = buf.len();
    if n == 0 {
        puts(out, "0");
        return;
    }
    while n > 0 {
        i -= 1;
        buf[i] = b'0' + (n % 10) as u8;
        n /= 10;
    }
    out.write(&buf[i..]);
}

const RC: [u64; 24] = [
    0x0000000000000001, 0x0000000000008082, 0x800000000000808a,
    0x8000000080008000, 0x000000000000808b, 0x0000000080000001,
    0x8000000080008081, 0x8000000000008009, 0x000000000000008a,
    0x0000000000000088, 0x0000000080008009, 0x000000008000000a,
    0x000000008000808b, 0x800000000000008b, 0x8000000000008089,
    0x8000000000008003, 0x8000000000008002, 0x8000000000000080,
    0x000000000000800a, 0x800000008000000a, 0x8000000080008081,
    0x8000000000008080, 0x0000000080000001, 0x8000000080008008,
];

const ROT: [u32; 25] = [
     0,  1, 62, 28, 27,
    36, 44,  6, 55, 20,
     3, 10, 43, 25, 39,
    41, 45, 15, 21,  8,
    18,  2, 61, 56, 14,
];

fn keccakf(st: &mut [u64; 25]) {
    let mut c = [0u64; 5];
    let mut b = [0u64; 25];
    for r in 0..24usize {
        for x in 0..5usize {
            c[x] = st[x] ^ st[x + 5] ^ st[x + 10] ^ st[x + 15] ^ st[x + 20];
        }
        for x in 0..5usize {
            let d = c[(x + 4) % 5] ^ c[(x + 1) % 5].rotate_left(1);
            for y in 0..5usize {
                st[x + 5 * y] ^= d;
            }
        }
        for x in 0..5usize {
            for y in 0..5usize {
                let idx = x + 5 * y;
                let nx = y;
                let ny = (2 * x + 3 * y) % 5;
                b[nx + 5 * ny] = st[idx].rotate_left(ROT[idx]);
            }
        }
        for x in 0..5usize {
            for y in 0..5usize {
                let i = x + 5 * y;
                st[i] = b[i] ^ ((!b[((x + 1) % 5) + 5 * y]) & b[((x + 2) % 5) + 5 * y]);
            }
        }
        st[0] ^= RC[r];
    }
}

struct Digest {
    len: usize,
    bytes: [u8; 64],
}

struct Sha3 {
    st: [u64; 25],
    buf: [u8; 144],
    pos: usize,
    rate: usize,
    outlen: usize,
}

impl Sha3 {
    fn bits(bits: u16) -> Option<Sha3> {
        let outlen = match bits {
            224 => 28usize,
            256 => 32,
            384 => 48,
            512 => 64,
            _ => return None,
        };
        Some(Sha3 {
            st: [0u64; 25],
            buf: [0u8; 144],
            pos: 0,
            rate: 200 - 2 * outlen,
            outlen,
        })
    }

    fn absorb_block(&mut self) {
        let lanes = self.rate / 8;
        for i in 0..lanes {
            let p = i * 8;
            let w = u64::from_le_bytes([
                self.buf[p], self.buf[p + 1], self.buf[p + 2], self.buf[p + 3],
                self.buf[p + 4], self.buf[p + 5], self.buf[p + 6], self.buf[p + 7],
            ]);
            self.st[i] ^= w;
        }
        keccakf(&mut self.st);
    }

    fn update(&mut self, mut data: &[u8]) {
        while !data.is_empty() {
            let room = self.rate - self.pos;
            let take = if data.len() < room { data.len() } else { room };
            let mut i = 0usize;
            while i < take {
                self.buf[self.pos + i] = data[i];
                i += 1;
            }
            self.pos += take;
            data = &data[take..];
            if self.pos == self.rate {
                self.absorb_block();
                self.pos = 0;
            }
        }
    }

    fn finish(mut self) -> Digest {
        let mut i = self.pos;
        while i < self.rate {
            self.buf[i] = 0;
            i += 1;
        }
        self.buf[self.pos] ^= 0x06;
        self.buf[self.rate - 1] ^= 0x80;
        self.absorb_block();
        let mut dig = Digest { len: self.outlen, bytes: [0u8; 64] };
        let mut out_pos = 0usize;
        let mut lane = 0usize;
        while out_pos < self.outlen {
            let w = self.st[lane].to_le_bytes();
            let take = if self.outlen - out_pos < 8 { self.outlen - out_pos } else { 8 };
            let mut k = 0usize;
            while k < take {
                dig.bytes[out_pos + k] = w[k];
                k += 1;
            }
            out_pos += take;
            lane += 1;
        }
        dig
    }
}

fn hex_val(c: u8) -> i8 {
    match c {
        b'0'..=b'9' => (c - b'0') as i8,
        b'a'..=b'f' => (c - b'a' + 10) as i8,
        b'A'..=b'F' => (c - b'A' + 10) as i8,
        _ => -1,
    }
}

fn print_hex(out: &mut dyn Sink, dig: &Digest) {
    const H: &[u8; 16] = b"0123456789abcdef";
    let mut buf = [0u8; 128];
    let mut i = 0usize;
    while i < dig.len {
        buf[2 * i] = H[(dig.bytes[i] >> 4) as usize];
        buf[2 * i + 1] = H[(dig.bytes[i] & 15) as usize];
        i += 1;
    }
    out.write(&buf[..2 * dig.len]);
}

fn parse_hex(s: &[u8], outlen: usize) -> Option<Digest> {
    if s.len() != outlen * 2 {
        return None;
    }
    let mut dig = Digest { len: outlen, bytes: [0u8; 64] };
    let mut i = 0usize;
    while i < outlen {
        let hi = hex_val(s[2 * i]);
        let lo = hex_val(s[2 * i + 1]);
        if hi < 0 || lo < 0 {
            return None;
        }
        dig.bytes[i] = ((hi as u8) << 4) | (lo as u8);
        i += 1;
    }
    Some(dig)
}

fn path_abs(shell: &Shell, name: &[u8], abs: &mut [u8; PATH_MAX]) -> Result<usize, i64> {
    let n = abs_raw_path(shell, name, abs)?;
    let e = lexical_path_error(&abs[..n], PATH_TARGET_NO_CREATE);
    if e != 0 {
        return Err(e);
    }
    Ok(n)
}

fn diag(out: &mut dyn Sink, name: &[u8], code: i64) {
    puts(out, "sha3sum: ");
    put_filename(out, name);
    puts(out, ": ");
    puts(out, errno_text(code));
    puts(out, "\n");
}

fn hash_stdin(stdin: &mut Stdin, bits: u16) -> Digest {
    let mut h = Sha3::bits(bits).unwrap();
    let mut buf = [0u8; fs::IO_MAX];
    loop {
        let n = stdin.read(&mut buf);
        if n == 0 {
            break;
        }
        h.update(&buf[..n]);
    }
    h.finish()
}

fn hash_named(
    shell: &mut Shell,
    name: &[u8],
    stdin: &mut Stdin,
    allow_stdin: bool,
    bits: u16,
) -> Result<Digest, i64> {
    if allow_stdin && name == b"-" {
        return Ok(hash_stdin(stdin, bits));
    }
    let mut abs = [0u8; PATH_MAX];
    let n = path_abs(shell, name, &mut abs)?;
    let ap = to_str(&abs[..n]);
    match fs::stat(ap) {
        Some(st) if st.mode == fs::MODE_DIR => return Err(SVC_EISDIR),
        None => return Err(SVC_ENOENT),
        Some(_) => {}
    }
    let fd = match fs::open(ap, false) {
        Some(f) => f,
        None => return Err(SVC_EACCES),
    };
    let mut h = Sha3::bits(bits).unwrap();
    let mut buf = [0u8; fs::IO_MAX];
    let mut err = None;
    loop {
        let r = fs::read(fd, &mut buf);
        if r < 0 {
            err = Some(SVC_EIO);
            break;
        }
        if r == 0 {
            break;
        }
        h.update(&buf[..r as usize]);
    }
    fs::close(fd);
    match err {
        Some(e) => Err(e),
        None => Ok(h.finish()),
    }
}

fn needs_escape(name: &[u8]) -> bool {
    let mut i = 0usize;
    while i < name.len() {
        if name[i] == b'\\' || name[i] == b'\n' {
            return true;
        }
        i += 1;
    }
    false
}

fn emit_escaped(out: &mut dyn Sink, name: &[u8]) {
    let mut i = 0usize;
    while i < name.len() {
        let c = name[i];
        if c == b'\\' {
            out.write(b"\\\\");
        } else if c == b'\n' {
            out.write(b"\\n");
        } else {
            out.write(&[c]);
        }
        i += 1;
    }
}

fn emit_digest(
    out: &mut dyn Sink,
    dig: &Digest,
    name: &[u8],
    binary: bool,
    tag: bool,
    zero: bool,
    bits: u16,
) {
    if tag {
        puts(out, "SHA3-");
        put_usize(out, bits as usize);
        puts(out, " (");
        if !zero && needs_escape(name) {
            out.write(b"\\");
            emit_escaped(out, name);
        } else {
            out.write(name);
        }
        puts(out, ") = ");
        print_hex(out, dig);
        out.write(if zero { b"\0" } else { b"\n" });
        return;
    }
    if !zero && needs_escape(name) {
        out.write(b"\\");
    }
    print_hex(out, dig);
    out.write(&[b' ', if binary { b'*' } else { b' ' }]);
    if !zero && needs_escape(name) {
        emit_escaped(out, name);
    } else {
        out.write(name);
    }
    out.write(if zero { b"\0" } else { b"\n" });
}

#[derive(Clone, Copy)]
struct Opts {
    bits: u16,
    binary: i8,
    check: bool,
    tag: bool,
    zero: bool,
    quiet: bool,
    status: bool,
    strict: bool,
    warn: bool,
    ignore_missing: bool,
}

fn try_help(out: &mut dyn Sink) {
    puts(out, "Try 'sha3sum --help' for more information.\n");
}

fn option_error(out: &mut dyn Sink, msg: &str) -> i32 {
    puts(out, "sha3sum: ");
    puts(out, msg);
    puts(out, "\n");
    try_help(out);
    1
}

const L_ALGO: usize = 0;
const L_BIN: usize = 1;
const L_CHECK: usize = 2;
const L_TAG: usize = 3;
const L_TEXT: usize = 4;
const L_ZERO: usize = 5;
const L_IGN: usize = 6;
const L_QUIET: usize = 7;
const L_STATUS: usize = 8;
const L_STRICT: usize = 9;
const L_WARN: usize = 10;
const L_HELP: usize = 11;
const L_VERSION: usize = 12;

struct LongDef {
    name: &'static [u8],
    has_arg: bool,
}
const LONGS: [LongDef; 13] = [
    LongDef { name: b"algorithm", has_arg: true },
    LongDef { name: b"binary", has_arg: false },
    LongDef { name: b"check", has_arg: false },
    LongDef { name: b"tag", has_arg: false },
    LongDef { name: b"text", has_arg: false },
    LongDef { name: b"zero", has_arg: false },
    LongDef { name: b"ignore-missing", has_arg: false },
    LongDef { name: b"quiet", has_arg: false },
    LongDef { name: b"status", has_arg: false },
    LongDef { name: b"strict", has_arg: false },
    LongDef { name: b"warn", has_arg: false },
    LongDef { name: b"help", has_arg: false },
    LongDef { name: b"version", has_arg: false },
];

fn alg_bits(s: &[u8]) -> Option<u16> {
    if s == b"224" || s == b"sha3-224" || s == b"SHA3-224" {
        Some(224)
    } else if s == b"256" || s == b"sha3-256" || s == b"SHA3-256" {
        Some(256)
    } else if s == b"384" || s == b"sha3-384" || s == b"SHA3-384" {
        Some(384)
    } else if s == b"512" || s == b"sha3-512" || s == b"SHA3-512" {
        Some(512)
    } else {
        None
    }
}

fn parse_opts(cmd: &Cmd, out: &mut dyn Sink, ops: &mut [usize; MAX_ARGS]) -> Result<(Opts, usize), i32> {
    let mut o = Opts {
        bits: 256,
        binary: -1,
        check: false,
        tag: false,
        zero: false,
        quiet: false,
        status: false,
        strict: false,
        warn: false,
        ignore_missing: false,
    };
    let mut nops = 0usize;
    let mut i = 1usize;
    let mut only = false;
    while i < cmd.argc {
        let a = cmd.argv[i];
        if !only && a == b"--" {
            only = true;
            i += 1;
            continue;
        }
        if !only && a.len() >= 2 && a[0] == b'-' && a[1] == b'-' {
            let body = &a[2..];
            let eq = body.iter().position(|&c| c == b'=');
            let name = if let Some(p) = eq { &body[..p] } else { body };
            let eqv = eq.map(|p| &body[p + 1..]);
            let mut exact: Option<usize> = None;
            let mut found: Option<usize> = None;
            let mut count = 0usize;
            let mut t = 0usize;
            while t < LONGS.len() {
                let m = LONGS[t].name;
                if name.len() <= m.len() && &m[..name.len()] == name {
                    count += 1;
                    if name.len() == m.len() {
                        exact = Some(t);
                    } else if found.is_none() {
                        found = Some(t);
                    }
                }
                t += 1;
            }
            let which = if let Some(x) = exact {
                x
            } else if count == 1 {
                found.unwrap()
            } else if count > 1 {
                puts(out, "sha3sum: option '");
                putb(out, a);
                puts(out, "' is ambiguous; possibilities:");
                let mut q = 0usize;
                while q < LONGS.len() {
                    let m = LONGS[q].name;
                    if name.len() <= m.len() && &m[..name.len()] == name {
                        puts(out, " '--");
                        putb(out, m);
                        puts(out, "'");
                    }
                    q += 1;
                }
                puts(out, "\n");
                try_help(out);
                return Err(1);
            } else {
                puts(out, "sha3sum: unrecognized option '");
                putb(out, a);
                puts(out, "'\n");
                try_help(out);
                return Err(1);
            };
            if !LONGS[which].has_arg && eqv.is_some() {
                puts(out, "sha3sum: option '--");
                putb(out, LONGS[which].name);
                puts(out, "' doesn't allow an argument\n");
                try_help(out);
                return Err(1);
            }
            let mut arg: Option<&[u8]> = eqv;
            if LONGS[which].has_arg && arg.is_none() {
                if i + 1 >= cmd.argc {
                    puts(out, "sha3sum: option '--");
                    putb(out, LONGS[which].name);
                    puts(out, "' requires an argument\n");
                    try_help(out);
                    return Err(1);
                }
                i += 1;
                arg = Some(cmd.argv[i]);
            }
            match which {
                L_ALGO => match alg_bits(arg.unwrap()) {
                    Some(b) => o.bits = b,
                    None => {
                        puts(out, "sha3sum: invalid algorithm: '");
                        putb(out, arg.unwrap());
                        puts(out, "'\nValid arguments are:\n  - 'sha3-224'\n  - 'sha3-256'\n  - 'sha3-384'\n  - 'sha3-512'\n");
                        try_help(out);
                        return Err(1);
                    }
                },
                L_BIN => o.binary = 1,
                L_TEXT => o.binary = 0,
                L_CHECK => o.check = true,
                L_TAG => o.tag = true,
                L_ZERO => o.zero = true,
                L_IGN => o.ignore_missing = true,
                L_QUIET => o.quiet = true,
                L_STATUS => o.status = true,
                L_STRICT => o.strict = true,
                L_WARN => o.warn = true,
                L_HELP => {
                    puts(out, SHA3SUM_HELP);
                    return Err(0);
                }
                L_VERSION => {
                    puts(out, "sha3sum (Novus OS nsh) 1.0\n");
                    return Err(0);
                }
                _ => {}
            }
            i += 1;
            continue;
        }
        if !only && a.len() >= 2 && a[0] == b'-' {
            let mut k = 1usize;
            let mut used_next = false;
            while k < a.len() {
                let c = a[k];
                match c {
                    b'b' => { o.binary = 1; k += 1; }
                    b't' => { o.binary = 0; k += 1; }
                    b'c' => { o.check = true; k += 1; }
                    b'z' => { o.zero = true; k += 1; }
                    b'w' => { o.warn = true; k += 1; }
                    b'a' => {
                        let val: &[u8] = if k + 1 < a.len() {
                            &a[k + 1..]
                        } else if i + 1 < cmd.argc {
                            used_next = true;
                            cmd.argv[i + 1]
                        } else {
                            puts(out, "sha3sum: option requires an argument -- 'a'\n");
                            try_help(out);
                            return Err(1);
                        };
                        match alg_bits(val) {
                            Some(b) => o.bits = b,
                            None => {
                                puts(out, "sha3sum: invalid algorithm: '");
                                putb(out, val);
                                puts(out, "'\n");
                                try_help(out);
                                return Err(1);
                            }
                        }
                        k = a.len();
                    }
                    _ => {
                        puts(out, "sha3sum: invalid option -- '");
                        out.write(&[c]);
                        puts(out, "'\n");
                        try_help(out);
                        return Err(1);
                    }
                }
            }
            i += 1;
            if used_next {
                i += 1;
            }
            continue;
        }
        if nops < MAX_ARGS {
            ops[nops] = i;
            nops += 1;
        }
        i += 1;
    }
    if o.tag && o.binary == 0 {
        return Err(option_error(out, "--tag does not support --text mode"));
    }
    if o.zero && o.check {
        return Err(option_error(out, "the --zero option is not supported when verifying checksums"));
    }
    if o.tag && o.check {
        return Err(option_error(out, "the --tag option is meaningless when verifying checksums"));
    }
    if o.binary >= 0 && o.check {
        return Err(option_error(out, "the --binary and --text options are meaningless when verifying checksums"));
    }
    if o.ignore_missing && !o.check {
        return Err(option_error(out, "the --ignore-missing option is meaningful only when verifying checksums"));
    }
    if o.status && !o.check {
        return Err(option_error(out, "the --status option is meaningful only when verifying checksums"));
    }
    if o.warn && !o.check {
        return Err(option_error(out, "the --warn option is meaningful only when verifying checksums"));
    }
    if o.quiet && !o.check {
        return Err(option_error(out, "the --quiet option is meaningful only when verifying checksums"));
    }
    if o.strict && !o.check {
        return Err(option_error(out, "the --strict option is meaningful only when verifying checksums"));
    }
    Ok((o, nops))
}

fn decode_name(raw: &[u8], escaped: bool, dec: &mut [u8; 2048]) -> Option<usize> {
    if !escaped {
        if raw.len() > 2048 {
            return None;
        }
        let mut i = 0usize;
        while i < raw.len() {
            dec[i] = raw[i];
            i += 1;
        }
        return Some(raw.len());
    }
    let mut i = 0usize;
    let mut n = 0usize;
    while i < raw.len() {
        if raw[i] == b'\\' && i + 1 < raw.len() {
            let c = raw[i + 1];
            if c == b'\\' {
                if n >= 2048 { return None; }
                dec[n] = b'\\';
                n += 1;
                i += 2;
                continue;
            } else if c == b'n' {
                if n >= 2048 { return None; }
                dec[n] = b'\n';
                n += 1;
                i += 2;
                continue;
            }
            return None;
        }
        if n >= 2048 { return None; }
        dec[n] = raw[i];
        n += 1;
        i += 1;
    }
    Some(n)
}

struct CheckStats {
    ok: usize,
    failed: usize,
    bad: usize,
    listed: usize,
    missing: usize,
}

fn parse_check_line(
    line: &[u8],
    outlen: usize,
    bits: u16,
    dec: &mut [u8; 2048],
) -> Option<(Digest, bool, usize)> {
    let hexlen = outlen * 2;
    if line.len() >= hexlen + 2 {
        if let Some(d) = parse_hex(&line[..hexlen], outlen) {
            if line[hexlen] == b' ' && (line[hexlen + 1] == b' ' || line[hexlen + 1] == b'*') {
                let raw = &line[hexlen + 2..];
                let esc = raw.first() == Some(&b'\\');
                let body = if esc { &raw[1..] } else { raw };
                if let Some(nlen) = decode_name(body, esc, dec) {
                    return Some((d, line[hexlen + 1] == b'*', nlen));
                }
            }
        }
    }
    /* BSD tag form: SHA3-256 (name) = hex */
    let tag_pre = if bits == 224 { &b"SHA3-224 ("[..] }
        else if bits == 256 { &b"SHA3-256 ("[..] }
        else if bits == 384 { &b"SHA3-384 ("[..] }
        else { &b"SHA3-512 ("[..] };
    if line.len() > tag_pre.len() + 3 + hexlen && &line[..tag_pre.len()] == tag_pre {
        let rest = &line[tag_pre.len()..];
        let close = rest.iter().position(|&c| c == b')');
        if let Some(ci) = close {
            if ci + 4 + hexlen == rest.len() && &rest[ci + 1..ci + 4] == b" = " {
                if let Some(d) = parse_hex(&rest[ci + 4..], outlen) {
                    if let Some(nlen) = decode_name(&rest[..ci], false, dec) {
                        return Some((d, false, nlen));
                    }
                }
            }
        }
    }
    None
}

fn list_line(
    line: &[u8],
    list_name: &[u8],
    check_stdin: bool,
    stats: &mut CheckStats,
    shell: &mut Shell,
    stdin: &mut Stdin,
    out: &mut dyn Sink,
    o: &Opts,
) {
    let outlen = (o.bits as usize) / 8;
    if line.is_empty() {
        return;
    }
    let mut dec = [0u8; 2048];
    let parsed = parse_check_line(line, outlen, o.bits, &mut dec);
    if parsed.is_none() {
        stats.bad += 1;
        if o.warn && !o.status {
            puts(out, "sha3sum: ");
            put_filename(out, list_name);
            puts(out, ": ");
            put_usize(out, stats.bad);
            puts(out, ": improperly formatted SHA3 checksum line\n");
        }
        return;
    }
    let (expect, _binary, nlen) = parsed.unwrap();
    stats.listed += 1;
    let nsl = &dec[..nlen];
    let mut abs = [0u8; PATH_MAX];
    let resolved = path_abs(shell, nsl, &mut abs);
    if resolved.is_err() {
        if o.ignore_missing && resolved.unwrap_err() == SVC_ENOENT {
            stats.missing += 1;
            return;
        }
        stats.failed += 1;
        if !o.status {
            puts(out, "sha3sum: ");
            put_filename(out, nsl);
            puts(out, ": ");
            puts(out, errno_text(resolved.unwrap_err()));
            puts(out, "\n");
            puts(out, "sha3sum: WARNING: ");
            put_usize(out, stats.failed);
            puts(out, " computed checksum");
            if stats.failed != 1 { puts(out, "s"); }
            puts(out, " did NOT match\n");
        }
        return;
    }
    match hash_named(shell, nsl, stdin, !check_stdin, o.bits) {
        Err(e) => {
            if o.ignore_missing && e == SVC_ENOENT {
                stats.missing += 1;
                return;
            }
            stats.failed += 1;
            if !o.status {
                puts(out, "sha3sum: ");
                put_filename(out, nsl);
                puts(out, ": ");
                puts(out, errno_text(e));
                puts(out, "\n");
            }
        }
        Ok(got) => {
            let same = got.len == expect.len && {
                let mut i = 0usize;
                let mut ok = true;
                while i < got.len {
                    if got.bytes[i] != expect.bytes[i] { ok = false; break; }
                    i += 1;
                }
                ok
            };
            if same {
                stats.ok += 1;
                if !o.quiet && !o.status {
                    if needs_escape(nsl) {
                        out.write(b"\\");
                        emit_escaped(out, nsl);
                    } else {
                        out.write(nsl);
                    }
                    puts(out, ": OK\n");
                }
            } else {
                stats.failed += 1;
                if !o.status {
                    if needs_escape(nsl) {
                        out.write(b"\\");
                        emit_escaped(out, nsl);
                    } else {
                        out.write(nsl);
                    }
                    puts(out, ": FAILED\n");
                }
            }
        }
    }
}

fn check_list(
    list_name: &[u8],
    from_stdin: bool,
    shell: &mut Shell,
    stdin: &mut Stdin,
    out: &mut dyn Sink,
    o: &Opts,
) -> bool {
    let mut stats = CheckStats { ok: 0, failed: 0, bad: 0, listed: 0, missing: 0 };
    if from_stdin {
        let mut buf = [0u8; 4096];
        let mut line = [0u8; 2048];
        let mut ll = 0usize;
        loop {
            let n = stdin.read(&mut buf);
            if n == 0 { break; }
            let mut i = 0usize;
            while i < n {
                let c = buf[i];
                if c == b'\n' {
                    let s = &line[..ll];
                    let s2 = if s.len() > 0 && s[s.len() - 1] == b'\r' { &s[..s.len() - 1] } else { s };
                    list_line(s2, list_name, true, &mut stats, shell, stdin, out, o);
                    ll = 0;
                } else if ll < 2048 {
                    line[ll] = c;
                    ll += 1;
                }
                i += 1;
            }
        }
        if ll > 0 {
            let s = &line[..ll];
            let s2 = if s.len() > 0 && s[s.len() - 1] == b'\r' { &s[..s.len() - 1] } else { s };
            list_line(s2, list_name, true, &mut stats, shell, stdin, out, o);
        }
    } else {
        let mut abs = [0u8; PATH_MAX];
        let n = match path_abs(shell, list_name, &mut abs) {
            Ok(x) => x,
            Err(e) => {
                diag(out, list_name, e);
                return false;
            }
        };
        let ap = to_str(&abs[..n]);
        match fs::stat(ap) {
            Some(st) if st.mode == fs::MODE_DIR => {
                diag(out, list_name, SVC_EISDIR);
                return false;
            }
            None => {
                diag(out, list_name, SVC_ENOENT);
                return false;
            }
            _ => {}
        }
        let fd = match fs::open(ap, false) {
            Some(f) => f,
            None => {
                diag(out, list_name, SVC_EACCES);
                return false;
            }
        };
        let mut buf = [0u8; fs::IO_MAX];
        let mut line = [0u8; 2048];
        let mut ll = 0usize;
        loop {
            let r = fs::read(fd, &mut buf);
            if r < 0 { break; }
            if r == 0 { break; }
            let n = r as usize;
            let mut i = 0usize;
            while i < n {
                let c = buf[i];
                if c == b'\n' {
                    let s = &line[..ll];
                    let s2 = if s.len() > 0 && s[s.len() - 1] == b'\r' { &s[..s.len() - 1] } else { s };
                    list_line(s2, list_name, false, &mut stats, shell, stdin, out, o);
                    ll = 0;
                } else if ll < 2048 {
                    line[ll] = c;
                    ll += 1;
                }
                i += 1;
            }
        }
        if ll > 0 {
            let s = &line[..ll];
            let s2 = if s.len() > 0 && s[s.len() - 1] == b'\r' { &s[..s.len() - 1] } else { s };
            list_line(s2, list_name, false, &mut stats, shell, stdin, out, o);
        }
        fs::close(fd);
    }
    if stats.listed == 0 && stats.bad > 0 {
        if !o.status {
            puts(out, "sha3sum: WARNING: ");
            put_usize(out, stats.bad);
            puts(out, " ");
            if stats.bad == 1 { puts(out, "line is"); } else { puts(out, "lines are"); }
            puts(out, " improperly formatted\n");
        }
        return false;
    }
    if stats.failed > 0 {
        if !o.status {
            puts(out, "sha3sum: WARNING: ");
            put_usize(out, stats.failed);
            puts(out, " computed checksum");
            if stats.failed != 1 { puts(out, "s"); }
            puts(out, " did NOT match\n");
        }
        return false;
    }
    if stats.ok == 0 && stats.missing == 0 {
        if !o.status {
            puts(out, "sha3sum: no properly formatted SHA3 checksum lines found\n");
        }
        return false;
    }
    if o.strict && stats.bad > 0 {
        if !o.status {
            puts(out, "sha3sum: WARNING: ");
            put_usize(out, stats.bad);
            puts(out, " ");
            if stats.bad == 1 { puts(out, "line is"); } else { puts(out, "lines are"); }
            puts(out, " improperly formatted\n");
        }
        return false;
    }
    if stats.bad > 0 && o.warn && !o.status {
        puts(out, "sha3sum: WARNING: ");
        put_usize(out, stats.bad);
        puts(out, " ");
        if stats.bad == 1 { puts(out, "line is"); } else { puts(out, "lines are"); }
        puts(out, " improperly formatted\n");
    }
    true
}

pub(super) fn cmd_sha3sum(
    shell: &mut Shell,
    cmd: &Cmd,
    stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    let mut ops = [0usize; MAX_ARGS];
    let (o, nops) = match parse_opts(cmd, out, &mut ops) {
        Ok(v) => v,
        Err(rc) => return rc,
    };
    if !o.check {
        if nops == 0 {
            let dig = hash_stdin(stdin, o.bits);
            emit_digest(out, &dig, b"-", o.binary == 1, o.tag, o.zero, o.bits);
            return 0;
        }
        let mut rc = 0i32;
        let mut k = 0usize;
        while k < nops {
            let name = cmd.argv[ops[k]];
            match hash_named(shell, name, stdin, true, o.bits) {
                Ok(dig) => emit_digest(out, &dig, name, o.binary == 1, o.tag, o.zero, o.bits),
                Err(e) => {
                    diag(out, name, e);
                    rc = 1;
                }
            }
            k += 1;
        }
        return rc;
    }
    let mut list_err = false;
    if nops == 0 {
        if !check_list(b"-", true, shell, stdin, out, &o) {
            list_err = true;
        }
    } else {
        let mut k = 0usize;
        while k < nops {
            let name = cmd.argv[ops[k]];
            let from_stdin = name == b"-";
            if !check_list(name, from_stdin, shell, stdin, out, &o) {
                list_err = true;
            }
            k += 1;
        }
    }
    if list_err { 1 } else { 0 }
}