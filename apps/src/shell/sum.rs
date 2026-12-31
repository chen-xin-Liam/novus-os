//! `sum`: checksum and block count for files (BSD or System V algorithm).
//!
//! Matches GNU coreutils `sum` 8.32: the default BSD algorithm rotates a
//! 16-bit checksum right by one bit and adds each byte, while `-s/--sysv`
//! sums bytes in a 32-bit accumulator and folds the carry into a 16-bit
//! checksum.  Block counts are ceiling(length / 1024) for BSD and
//! ceiling(length / 512) for System V.  BSD prints the file name only when
//! more than one operand was supplied; System V always prints the name for
//! explicit operands (including `-`).  All storage is stack/local (no heap).

use super::csplit::{errno_text, input_operand_path};
use super::cut::put_filename;
use super::{to_str, Cmd, Sink, Shell, Stdin, MAX_ARGS, PATH_MAX};
use crate::fs;
use crate::sys::{SVC_EACCES, SVC_EIO, SVC_EISDIR, SVC_ENOENT};

const SUM_TRY: &[u8] = b"Try 'sum --help' for more information.\n";
const SUM_HELP: &[u8] = br#"Usage: sum [OPTION]... [FILE]...
Print checksum and block counts for each FILE.

With no FILE, or when FILE is -, read standard input.

  -r              use BSD sum algorithm, use 1K blocks
  -s, --sysv      use System V sum algorithm, use 512 bytes blocks
      --help     display this help and exit
      --version  output version information and exit

GNU coreutils online help: <https://www.gnu.org/software/coreutils/>
Report any translation bugs to <https://translationproject.org/team/>
Full documentation <https://www.gnu.org/software/coreutils/sum>
or available locally via: info '(coreutils) sum invocation'
"#;

fn puts(out: &mut dyn Sink, s: &str) {
    out.write(s.as_bytes());
}

fn putb(out: &mut dyn Sink, b: &[u8]) {
    out.write(b);
}

fn diag(out: &mut dyn Sink, name: &[u8], msg: &str) {
    puts(out, "sum: ");
    put_filename(out, name);
    puts(out, ": ");
    puts(out, msg);
    puts(out, "\n");
}

fn write_uint(out: &mut dyn Sink, mut v: u64, width: usize, zero_pad: bool) {
    let mut digits = [0u8; 20];
    let mut n = 0usize;
    if v == 0 {
        digits[0] = b'0';
        n = 1;
    } else {
        while v > 0 && n < digits.len() {
            digits[n] = b'0' + (v % 10) as u8;
            v /= 10;
            n += 1;
        }
    }
    let pad = if width > n { width - n } else { 0 };
    let pad_byte = if zero_pad { b'0' } else { b' ' };
    let mut k = 0usize;
    while k < pad {
        out.write(&[pad_byte]);
        k += 1;
    }
    let mut k = n;
    while k > 0 {
        k -= 1;
        out.write(&[digits[k]]);
    }
}

fn blocks_for(bytes: u64, block: u64) -> u64 {
    if bytes == 0 {
        0
    } else {
        (bytes - 1) / block + 1
    }
}

struct SumState {
    bsd: u16,
    sysv: u32,
    bytes: u64,
}

impl SumState {
    fn new() -> SumState {
        SumState { bsd: 0, sysv: 0, bytes: 0 }
    }

    fn feed(&mut self, buf: &[u8], sysv: bool) {
        self.bytes = self.bytes.wrapping_add(buf.len() as u64);
        if sysv {
            let mut s = self.sysv;
            for &b in buf {
                s = s.wrapping_add(b as u32);
            }
            self.sysv = s;
        } else {
            let mut c = self.bsd as u32;
            for &b in buf {
                c = (c >> 1) + ((c & 1) << 15);
                c = (c + b as u32) & 0xffff;
            }
            self.bsd = c as u16;
        }
    }

    fn sysv_folded(&self) -> u32 {
        let s = self.sysv;
        let r = (s & 0xffff) + (s >> 16);
        ((r & 0xffff) + (r >> 16)) & 0xffff
    }

    fn print(&self, name: &[u8], print_name: bool, sysv: bool, out: &mut dyn Sink) {
        if sysv {
            write_uint(out, self.sysv_folded() as u64, 0, false);
            out.write(b" ");
            write_uint(out, blocks_for(self.bytes, 512), 0, false);
            if print_name {
                out.write(b" ");
                putb(out, name);
            }
            out.write(b"\n");
        } else {
            write_uint(out, self.bsd as u64, 5, true);
            out.write(b" ");
            write_uint(out, blocks_for(self.bytes, 1024), 5, false);
            if print_name {
                out.write(b" ");
                putb(out, name);
            }
            out.write(b"\n");
        }
    }
}

fn sum_stdin(st: &mut SumState, sysv: bool, stdin: &mut Stdin) -> bool {
    let mut buf = [0u8; 4096];
    loop {
        let n = stdin.read(&mut buf);
        if n == 0 {
            return true;
        }
        st.feed(&buf[..n], sysv);
    }
}

fn sum_file(
    shell: &Shell,
    name: &[u8],
    st: &mut SumState,
    sysv: bool,
    out: &mut dyn Sink,
    stdin: &mut Stdin,
) -> bool {
    if name == b"-" {
        return sum_stdin(st, sysv, stdin);
    }
    let mut abs = [0u8; PATH_MAX];
    let n = match input_operand_path(shell, name, &mut abs) {
        Ok(n) => n,
        Err(code) => {
            diag(out, name, errno_text(code));
            return false;
        }
    };
    let ap = to_str(&abs[..n]);
    match fs::stat(ap) {
        None => {
            diag(out, name, errno_text(SVC_ENOENT));
            return false;
        }
        Some(s) if s.mode == fs::MODE_DIR => {
            diag(out, name, errno_text(SVC_EISDIR));
            return false;
        }
        Some(_) => {}
    }
    let fd = match fs::open(ap, false) {
        Some(f) => f,
        None => {
            diag(out, name, errno_text(SVC_EACCES));
            return false;
        }
    };
    let mut buf = [0u8; 4096];
    let mut ok = true;
    loop {
        let r = fs::read(fd, &mut buf);
        if r < 0 {
            diag(out, name, errno_text(SVC_EIO));
            ok = false;
            break;
        }
        if r == 0 {
            break;
        }
        st.feed(&buf[..r as usize], sysv);
    }
    fs::close(fd);
    ok
}

#[derive(Clone, Copy)]
enum LongMatch {
    None,
    Sysv,
    Help,
    Version,
    Arg(&'static str),
    Ambiguous,
}

/* Match GNU getopt_long's unique-prefix handling for sum's three long
   options.  All three are no-argument options; a value after '=' reports
   the canonical option name, even when the option was abbreviated. */
fn long_option(arg: &[u8]) -> LongMatch {
    let rest = &arg[2..];
    let (name, has_eq) = match rest.iter().position(|&c| c == b'=') {
        Some(i) => (&rest[..i], true),
        None => (rest, false),
    };
    let opts: [(&[u8], LongMatch, &'static str); 3] = [
        (b"sysv", LongMatch::Sysv, "sysv"),
        (b"help", LongMatch::Help, "help"),
        (b"version", LongMatch::Version, "version"),
    ];
    let mut found: Option<LongMatch> = None;
    let mut canonical: &'static str = "";
    let mut matches = 0usize;
    for &(opt, id, canon) in opts.iter() {
        if opt.starts_with(name) {
            found = Some(id);
            canonical = canon;
            matches += 1;
        }
    }
    if matches == 1 {
        if has_eq {
            LongMatch::Arg(canonical)
        } else {
            found.unwrap_or(LongMatch::None)
        }
    } else if matches > 1 {
        LongMatch::Ambiguous
    } else {
        LongMatch::None
    }
}
pub(super) fn cmd_sum(
    shell: &mut Shell,
    cmd: &Cmd,
    stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    let mut sysv = false;
    let mut operands: [&[u8]; MAX_ARGS] = [b""; MAX_ARGS];
    let mut nops = 0usize;
    let mut only = false;
    let mut i = 1usize;
    while i < cmd.argc {
        let a = cmd.argv[i];
        if !only && a == b"--" {
            only = true;
            i += 1;
            continue;
        }
        if !only && a.len() > 2 && a[0] == b'-' && a[1] == b'-' {
            match long_option(a) {
                LongMatch::Sysv => sysv = true,
                LongMatch::Help => {
                    out.write(SUM_HELP);
                    return 0;
                }
                LongMatch::Version => {
                    puts(out, "sum (Novus OS nsh) 1.0\n");
                    return 0;
                }
                LongMatch::Arg(canon) => {
                    puts(out, "sum: option '--");
                    puts(out, canon);
                    puts(out, "' doesn't allow an argument\n");
                    out.write(SUM_TRY);
                    return 1;
                }
                LongMatch::Ambiguous => {
                    puts(out, "sum: option '");
                    putb(out, a);
                    puts(out, "' is ambiguous; possibilities: '--sysv' '--help' '--version'\n");
                    out.write(SUM_TRY);
                    return 1;
                }
                LongMatch::None => {
                    puts(out, "sum: unrecognized option '");
                    putb(out, a);
                    puts(out, "'\n");
                    out.write(SUM_TRY);
                    return 1;
                }
            }
            i += 1;
            continue;
        }
        if !only && a.len() > 1 && a[0] == b'-' {
            let mut k = 1usize;
            while k < a.len() {
                match a[k] {
                    b'r' => sysv = false,
                    b's' => sysv = true,
                    c => {
                        puts(out, "sum: invalid option -- '");
                        out.write(&[c]);
                        puts(out, "'\n");
                        out.write(SUM_TRY);
                        return 1;
                    }
                }
                k += 1;
            }
            i += 1;
            continue;
        }
        if nops < MAX_ARGS {
            operands[nops] = a;
            nops += 1;
        }
        i += 1;
    }

    let mut rc = 0i32;
    if nops == 0 {
        let mut st = SumState::new();
        if !sum_stdin(&mut st, sysv, stdin) {
            rc = 1;
        } else {
            st.print(b"-", false, sysv, out);
        }
        return rc;
    }
    let print_name_bsd = nops > 1;
    for k in 0..nops {
        let name = operands[k];
        let mut st = SumState::new();
        let ok = sum_file(shell, name, &mut st, sysv, out, stdin);
        if ok {
            let print_name = if sysv { true } else { print_name_bsd };
            st.print(name, print_name, sysv, out);
        } else {
            rc = 1;
        }
    }
    rc
}
