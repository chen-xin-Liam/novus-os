//! `strings`: print printable character sequences from files.
//!
//! Matches the commonly used GNU binutils `strings` 2.38 behavior: scan
//! files or standard input for runs of printable characters (tab plus
//! 0x20..0x7e for 7-bit, 8-bit extends to 0x80..0xff, and `-w` accepts
//! newline/vertical-tab/form-feed/carriage-return), print the byte offset
//! with `-t`/`-o`, prefix the file name with `-f`, choose 16/32-bit
//! big/little endian code units with `-e`, and set the output separator
//! with `-s`.  All storage is static (no heap).

use super::{to_str, Cmd, Sink, Shell, Stdin, MAX_ARGS, PATH_MAX};
use crate::fs;

const STRINGS_HELP: &str = "Usage: strings [option(s)] [file(s)]\n Display printable strings in [file(s)] (stdin by default)\n The options are:\n  -a - --all                Scan the entire file, not just the data section [default]\n  -d --data                 Only scan the data sections in the file\n  -f --print-file-name      Print the name of the file before each string\n  -n <number>               Locate & print any sequence of at least <number>\n    --bytes=<number>         displayable characters.  (The default is 4).\n  -t --radix={o,d,x}        Print the location of the string in base 8, 10 or 16\n  -w --include-all-whitespace Include all whitespace as valid string characters\n  -o                        An alias for --radix=o\n  -T --target=<BFDNAME>     Specify the binary file format\n  -e --encoding={s,S,b,l,B,L} Select character size and endianness:\n                            s = 7-bit, S = 8-bit, {b,l} = 16-bit, {B,L} = 32-bit\n  --unicode={default|show|invalid|hex|escape|highlight}\n  -U {d|s|i|x|e|h}          Specify how to treat UTF-8 encoded unicode characters\n  -s --output-separator=<string> String used to separate strings in output.\n  @<file>                   Read options from <file>\n  -h --help                 Display this information\n  -v -V --version           Print the program's version number\nstrings: supported targets: elf64-x86-64 elf32-i386 elf32-iamcu elf32-x86-64 pei-i386 pe-x86-64 pei-x86-64 elf64-l1om elf64-k1om elf64-little elf64-big elf32-little elf32-big pe-bigobj-x86-64 pe-i386 srec symbolsrec verilog tekhex binary ihex plugin\nReport bugs to <https://sourceware.org/bugzilla/>\n";

const VERSION: &str = "strings (Novus OS nsh) 1.0\n";

/// Maximum supported minimum string length (buffered before a string is
/// confirmed).  Larger `-n` values are accepted but cannot confirm a string.
const STR_CAP: usize = 65536;
const BUF_CAP: usize = 4096;

#[derive(Clone, Copy, PartialEq)]
enum Radix {
    None,
    Oct,
    Dec,
    Hex,
}

const LONGS: [(&[u8], bool); 12] = [
    (b"all", false),
    (b"bytes", true),
    (b"data", false),
    (b"encoding", true),
    (b"help", false),
    (b"include-all-whitespace", false),
    (b"output-separator", true),
    (b"print-file-name", false),
    (b"radix", true),
    (b"target", true),
    (b"unicode", true),
    (b"version", false),
];

fn puts(out: &mut dyn Sink, s: &str) {
    out.write(s.as_bytes());
}

fn putb(out: &mut dyn Sink, b: &[u8]) {
    out.write(b);
}

fn find_long(key: &[u8]) -> (Option<(&'static [u8], bool)>, usize) {
    let mut hit = None;
    let mut count = 0usize;
    for &(name, req) in LONGS.iter() {
        if name.starts_with(key) {
            if count == 0 {
                hit = Some((name, req));
            }
            count += 1;
        }
    }
    (hit, count)
}

fn unsupported(out: &mut dyn Sink, opt: &str) -> i32 {
    puts(out, "strings: option '");
    puts(out, opt);
    puts(out, "' is not supported by nsh strings\n");
    1
}

fn help_error(out: &mut dyn Sink) -> i32 {
    puts(out, STRINGS_HELP);
    1
}

fn short_missing_arg(out: &mut dyn Sink, ch: u8) -> i32 {
    puts(out, "strings: option requires an argument -- '");
    out.write(&[ch]);
    puts(out, "'\n");
    help_error(out)
}

fn long_missing_arg(out: &mut dyn Sink, name: &[u8]) -> i32 {
    puts(out, "strings: option '--");
    putb(out, name);
    puts(out, "' requires an argument\n");
    help_error(out)
}

fn long_no_arg(out: &mut dyn Sink, name: &[u8]) -> i32 {
    puts(out, "strings: option '--");
    putb(out, name);
    puts(out, "' doesn't allow an argument\n");
    help_error(out)
}

fn set_radix(radix: &mut Radix, arg: &[u8]) -> bool {
    if arg.len() != 1 {
        return false;
    }
    match arg[0] {
        b'o' => *radix = Radix::Oct,
        b'd' => *radix = Radix::Dec,
        b'x' => *radix = Radix::Hex,
        _ => return false,
    }
    true
}

fn set_encoding(enc: &mut u8, arg: &[u8]) -> bool {
    if arg.len() != 1 {
        return false;
    }
    match arg[0] {
        b's' | b'S' | b'b' | b'l' | b'B' | b'L' => *enc = arg[0],
        _ => return false,
    }
    true
}

fn is_ws_byte(b: u8) -> bool {
    b == b' ' || b == b'\t' || b == b'\n' || b == b'\r' || b == 0x0b || b == 0x0c
}

/// GNU strings parses -n with strtoul followed by a minimum-length check:
/// leading whitespace and a sign are accepted, trailing garbage is rejected,
/// an empty string reaches the "length 0" diagnostic, and overflow/negative
/// values saturate to a very large unsigned length (no string qualifies).
fn parse_min(out: &mut dyn Sink, arg: &[u8]) -> Option<u64> {
    let mut p = 0usize;
    while p < arg.len() && is_ws_byte(arg[p]) {
        p += 1;
    }
    let mut neg = false;
    if p < arg.len() && (arg[p] == b'+' || arg[p] == b'-') {
        neg = arg[p] == b'-';
        p += 1;
    }
    let ds = p;
    let mut val: u64 = 0;
    let mut overflow = false;
    while p < arg.len() && arg[p].is_ascii_digit() {
        let d = (arg[p] - b'0') as u64;
        if !overflow {
            if val > (u64::MAX - d) / 10 {
                overflow = true;
                val = u64::MAX;
            } else {
                val = val * 10 + d;
            }
        }
        p += 1;
    }
    if p != arg.len() {
        puts(out, "strings: invalid integer argument ");
        putb(out, arg);
        puts(out, "\n");
        return None;
    }
    if p == ds {
        if arg.is_empty() {
            puts(out, "strings: invalid minimum string length 0\n");
        } else {
            puts(out, "strings: invalid integer argument ");
            putb(out, arg);
            puts(out, "\n");
        }
        return None;
    }
    if overflow {
        val = u64::MAX;
    }
    if neg {
        val = 0u64.wrapping_sub(val);
    }
    if val == 0 {
        puts(out, "strings: invalid minimum string length 0\n");
        return None;
    }
    Some(val)
}

fn put_offset(out: &mut dyn Sink, v: u64, radix: Radix) {
    let base: u64 = match radix {
        Radix::Oct => 8,
        Radix::Hex => 16,
        _ => 10,
    };
    let digits = b"0123456789abcdef";
    let mut buf = [0u8; 24];
    let mut i = buf.len();
    let mut n = v;
    loop {
        i -= 1;
        buf[i] = digits[(n % base) as usize];
        n /= base;
        if n == 0 {
            break;
        }
    }
    let start = i;
    let len = buf.len() - start;
    let mut pad = 7usize;
    while pad > len {
        out.write(b" ");
        pad -= 1;
    }
    out.write(&buf[start..]);
    out.write(b" ");
}

struct ByteStream {
    fd: u64,
    is_stdin: bool,
    buf: [u8; BUF_CAP],
    pos: usize,
    len: usize,
    eof: bool,
}

impl ByteStream {
    fn file(fd: u64) -> ByteStream {
        ByteStream { fd, is_stdin: false, buf: [0; BUF_CAP], pos: 0, len: 0, eof: false }
    }

    fn stdin() -> ByteStream {
        ByteStream { fd: 0, is_stdin: true, buf: [0; BUF_CAP], pos: 0, len: 0, eof: false }
    }

    fn next(&mut self, stdin: &mut Stdin) -> Option<u8> {
        if self.pos >= self.len {
            if self.eof {
                return None;
            }
            let n = if self.is_stdin {
                stdin.read(&mut self.buf)
            } else {
                let r = fs::read(self.fd, &mut self.buf);
                if r < 0 { 0 } else { r as usize }
            };
            self.pos = 0;
            self.len = n;
            if n == 0 {
                self.eof = true;
                return None;
            }
        }
        let b = self.buf[self.pos];
        self.pos += 1;
        Some(b)
    }
}

struct Window {
    stream: ByteStream,
    w: [u8; 4],
    n: usize,
    off: u64,
}

impl Window {
    fn new(stream: ByteStream) -> Window {
        Window { stream, w: [0; 4], n: 0, off: 0 }
    }

    fn ensure(&mut self, need: usize, stdin: &mut Stdin) {
        while self.n < need && self.n < 4 {
            match self.stream.next(stdin) {
                Some(b) => {
                    self.w[self.n] = b;
                    self.n += 1;
                }
                None => break,
            }
        }
    }

    fn take(&mut self, k: usize) {
        let mut j = k;
        while j < self.n {
            self.w[j - k] = self.w[j];
            j += 1;
        }
        self.n -= k;
        self.off += k as u64;
    }
}

fn char_size(enc: u8) -> usize {
    match enc {
        b'b' | b'l' => 2,
        b'B' | b'L' => 4,
        _ => 1,
    }
}

fn decode_unit(w: &[u8], enc: u8) -> u32 {
    match enc {
        b'b' => ((w[0] as u32) << 8) | w[1] as u32,
        b'l' => ((w[1] as u32) << 8) | w[0] as u32,
        b'B' => {
            ((w[0] as u32) << 24)
                | ((w[1] as u32) << 16)
                | ((w[2] as u32) << 8)
                | w[3] as u32
        }
        b'L' => {
            ((w[3] as u32) << 24)
                | ((w[2] as u32) << 16)
                | ((w[1] as u32) << 8)
                | w[0] as u32
        }
        _ => w[0] as u32,
    }
}

fn is_printable(c: u32, enc: u8, all_ws: bool) -> bool {
    if c == 0x09 || (0x20..=0x7e).contains(&c) {
        return true;
    }
    if all_ws && (0x0a..=0x0d).contains(&c) {
        return true;
    }
    enc == b'S' && (0x80..=0xff).contains(&c)
}

fn diag_file(out: &mut dyn Sink, name: &[u8], msg: &str) {
    puts(out, "strings: '");
    putb(out, name);
    puts(out, "': ");
    puts(out, msg);
    puts(out, "\n");
}

fn diag_dir(out: &mut dyn Sink, name: &[u8]) {
    puts(out, "strings: Warning: '");
    putb(out, name);
    puts(out, "' is a directory\n");
}

struct Opts {
    min_len: u64,
    radix: Radix,
    print_name: bool,
    all_ws: bool,
    enc: u8,
    sep_tok: usize,
    sep_off: usize,
    sep_len: usize,
    ops: [usize; MAX_ARGS],
    nops: usize,
}

impl Opts {
    fn sep<'a>(&self, cmd: &'a Cmd) -> &'a [u8] {
        if self.sep_tok == usize::MAX {
            b"\n"
        } else {
            let a = cmd.argv[self.sep_tok];
            &a[self.sep_off..self.sep_off + self.sep_len]
        }
    }
}

fn write_prefix(out: &mut dyn Sink, opts: &Opts, label: &[u8], start: u64) {
    if opts.print_name {
        putb(out, label);
        puts(out, ": ");
    }
    if opts.radix != Radix::None {
        put_offset(out, start, opts.radix);
    }
}

fn scan_stream(
    stream: ByteStream,
    label: &[u8],
    opts: &Opts,
    cmd: &Cmd,
    stdin: &mut Stdin,
    out: &mut dyn Sink,
) {
    let cs = char_size(opts.enc);
    let buffered = opts.min_len <= STR_CAP as u64;
    let sep = opts.sep(cmd);
    let mut win = Window::new(stream);
    let mut sbuf = [0u8; STR_CAP];
    let mut slen = 0usize;
    let mut active = false;
    let mut emitting = false;
    let mut start = 0u64;

    loop {
        win.ensure(cs, stdin);
        if win.n < cs {
            if win.n == 0 {
                break;
            }
            if active && emitting {
                putb(out, sep);
            }
            active = false;
            emitting = false;
            slen = 0;
            win.take(1);
            continue;
        }
        let c = decode_unit(&win.w[..cs], opts.enc);
        if is_printable(c, opts.enc, opts.all_ws) {
            if !active {
                active = true;
                emitting = false;
                slen = 0;
                start = win.off;
            }
            let ch = c as u8;
            if emitting {
                out.write(&[ch]);
            } else if buffered {
                sbuf[slen] = ch;
                slen += 1;
                if slen as u64 >= opts.min_len {
                    write_prefix(out, opts, label, start);
                    out.write(&sbuf[..slen]);
                    emitting = true;
                }
            }
            win.take(cs);
        } else {
            if active && emitting {
                putb(out, sep);
            }
            active = false;
            emitting = false;
            slen = 0;
            win.take(1);
        }
    }
    if active && emitting {
        putb(out, sep);
    }
    if !win.stream.is_stdin {
        fs::close(win.stream.fd);
    }
}

fn open_input(shell: &Shell, name: &[u8], out: &mut dyn Sink) -> Option<ByteStream> {
    if name.is_empty() {
        diag_file(out, name, "No such file");
        return None;
    }
    let mut abs = [0u8; PATH_MAX];
    let n = shell.abs_path(name, &mut abs);
    if n == 0 {
        diag_file(out, name, "No such file");
        return None;
    }
    let ap = to_str(&abs[..n]);
    match fs::stat(ap) {
        None => {
            if fs::stat_code(ap) == fs::ERR_DENIED {
                diag_file(out, name, "Permission denied");
            } else {
                diag_file(out, name, "No such file");
            }
            None
        }
        Some(st) if st.mode == fs::MODE_DIR => {
            diag_dir(out, name);
            None
        }
        Some(_) => match fs::open(ap, false) {
            Some(fd) => Some(ByteStream::file(fd)),
            None => {
                diag_file(out, name, "Permission denied");
                None
            }
        },
    }
}

pub(super) fn cmd_strings(
    shell: &mut Shell,
    cmd: &Cmd,
    stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    let mut opts = Opts {
        min_len: 4,
        radix: Radix::None,
        print_name: false,
        all_ws: false,
        enc: b's',
        sep_tok: usize::MAX,
        sep_off: 0,
        sep_len: 0,
        ops: [0; MAX_ARGS],
        nops: 0,
    };
    let mut opts_done = false;
    let mut i = 1usize;

    while i < cmd.argc {
        let a = cmd.argv[i];
        if !opts_done && a == b"--" {
            opts_done = true;
            i += 1;
            continue;
        }
        if !opts_done && a.len() > 2 && a[0] == b'-' && a[1] == b'-' {
            let body = &a[2..];
            let mut eq = None;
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
            let (found, count) = find_long(key);
            if count == 0 {
                puts(out, "strings: unrecognized option '");
                putb(out, a);
                puts(out, "'\n");
                return help_error(out);
            }
            if count > 1 {
                puts(out, "strings: option '");
                putb(out, a);
                puts(out, "' is ambiguous; possibilities:");
                for &(opt, _) in LONGS.iter() {
                    if opt.starts_with(key) {
                        puts(out, " '--");
                        putb(out, opt);
                        puts(out, "'");
                    }
                }
                puts(out, "\n");
                return help_error(out);
            }
            let (name, req) = found.unwrap();
            if !req && eq.is_some() {
                return long_no_arg(out, name);
            }
            let val: &[u8];
            let mut val_tok = i;
            let mut val_off = 0usize;
            if req {
                if let Some(q) = eq {
                    val = &a[q + 3..];
                    val_off = q + 3;
                } else if i + 1 < cmd.argc {
                    i += 1;
                    val_tok = i;
                    val = cmd.argv[i];
                } else {
                    return long_missing_arg(out, name);
                }
            } else {
                val = b"";
            }
            match name {
                b"all" => {}
                b"data" => return unsupported(out, "--data"),
                b"print-file-name" => opts.print_name = true,
                b"bytes" => {
                    let Some(v) = parse_min(out, val) else { return 1 };
                    opts.min_len = v;
                }
                b"radix" => {
                    if !set_radix(&mut opts.radix, val) {
                        return help_error(out);
                    }
                }
                b"include-all-whitespace" => opts.all_ws = true,
                b"target" => return unsupported(out, "--target"),
                b"encoding" => {
                    if !set_encoding(&mut opts.enc, val) {
                        return help_error(out);
                    }
                }
                b"unicode" => return unsupported(out, "--unicode"),
                b"output-separator" => {
                    opts.sep_tok = val_tok;
                    opts.sep_off = val_off;
                    opts.sep_len = val.len();
                }
                b"help" => {
                    puts(out, STRINGS_HELP);
                    return 0;
                }
                b"version" => {
                    puts(out, VERSION);
                    return 0;
                }
                _ => return help_error(out),
            }
            i += 1;
            continue;
        }
        if !opts_done && a.len() > 1 && a[0] == b'-' {
            let mut q = 1usize;
            while q < a.len() {
                let ch = a[q];
                match ch {
                    b'a' => q += 1,
                    b'd' => return unsupported(out, "-d"),
                    b'f' => {
                        opts.print_name = true;
                        q += 1;
                    }
                    b'w' => {
                        opts.all_ws = true;
                        q += 1;
                    }
                    b'o' => {
                        opts.radix = Radix::Oct;
                        q += 1;
                    }
                    b'h' => {
                        puts(out, STRINGS_HELP);
                        return 0;
                    }
                    b'v' | b'V' => {
                        puts(out, VERSION);
                        return 0;
                    }
                    b'n' | b't' | b'e' | b's' | b'T' | b'U' => {
                        let val: &[u8];
                        let mut val_tok = i;
                        let mut val_off = 0usize;
                        if q + 1 < a.len() {
                            val_off = q + 1;
                            val = &a[val_off..];
                        } else if i + 1 < cmd.argc {
                            i += 1;
                            val_tok = i;
                            val = cmd.argv[i];
                        } else {
                            return short_missing_arg(out, ch);
                        }
                        match ch {
                            b'n' => {
                                let Some(v) = parse_min(out, val) else { return 1 };
                                opts.min_len = v;
                            }
                            b't' => {
                                if !set_radix(&mut opts.radix, val) {
                                    return help_error(out);
                                }
                            }
                            b'e' => {
                                if !set_encoding(&mut opts.enc, val) {
                                    return help_error(out);
                                }
                            }
                            b's' => {
                                opts.sep_tok = val_tok;
                                opts.sep_off = val_off;
                                opts.sep_len = val.len();
                            }
                            b'T' => return unsupported(out, "-T"),
                            b'U' => return unsupported(out, "-U"),
                            _ => return help_error(out),
                        }
                        q = a.len();
                    }
                    _ => {
                        puts(out, "strings: invalid option -- '");
                        out.write(&[ch]);
                        puts(out, "'\n");
                        return help_error(out);
                    }
                }
            }
            i += 1;
            continue;
        }
        if a.len() > 1 && a[0] == b'@' {
            puts(out, "strings: response file '");
            putb(out, a);
            puts(out, "' is not supported by nsh strings\n");
            return 1;
        }
        opts.ops[opts.nops] = i;
        opts.nops += 1;
        i += 1;
    }

    let mut rc = 0;
    if opts.nops == 0 {
        scan_stream(ByteStream::stdin(), b"{standard input}", &opts, cmd, stdin, out);
    } else {
        let mut real = 0usize;
        let mut k = 0usize;
        while k < opts.nops {
            if cmd.argv[opts.ops[k]] != b"-" {
                real += 1;
            }
            k += 1;
        }
        if real == 0 {
            return help_error(out);
        }
        k = 0;
        while k < opts.nops {
            let name = cmd.argv[opts.ops[k]];
            k += 1;
            if name == b"-" {
                continue;
            }
            let Some(stream) = open_input(shell, name, out) else {
                rc = 1;
                continue;
            };
            scan_stream(stream, name, &opts, cmd, stdin, out);
        }
    }
    rc
}