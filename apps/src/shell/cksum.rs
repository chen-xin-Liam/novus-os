//! `cksum`: POSIX CRC-32 checksum and byte count.
//!
//! Scripts use `cksum` as a fast integrity check and to compare files
//! portably.  This implementation follows the POSIX/BSD CRC-32 algorithm
//! (polynomial 0x04C11DB7, MSB-first, initial value 0, length bytes appended
//! least-significant first, final complement) and streams input in
//! `fs::IO_MAX` chunks so files of any size work without a heap.

use super::csplit::{errno_text, input_operand_path};
use super::cut::put_filename;
use super::{to_str, Cmd, Sink, Shell, Stdin, MAX_ARGS, PATH_MAX};
use crate::fs;
use crate::sys::{SVC_EACCES, SVC_EIO, SVC_EISDIR, SVC_ENOENT};

const CKSUM_HELP: &[u8] = br#"Usage: cksum [FILE]...
  or:  cksum [OPTION]
Print CRC checksum and byte counts of each FILE.

      --help     display this help and exit
      --version  output version information and exit

GNU coreutils online help: <https://www.gnu.org/software/coreutils/>
Report any translation bugs to <https://translationproject.org/team/>
Full documentation <https://www.gnu.org/software/coreutils/cksum>
or available locally via: info '(coreutils) cksum invocation'
"#;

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

fn make_table() -> [u32; 256] {
    let mut table = [0u32; 256];
    let mut i = 0usize;
    while i < 256 {
        let mut c = (i as u32) << 24;
        let mut k = 0usize;
        while k < 8 {
            if c & 0x8000_0000 != 0 {
                c = (c << 1) ^ 0x04c1_1db7;
            } else {
                c <<= 1;
            }
            k += 1;
        }
        table[i] = c;
        i += 1;
    }
    table
}

fn crc_update(crc: u32, data: &[u8], table: &[u32; 256]) -> u32 {
    let mut c = crc;
    let mut i = 0usize;
    while i < data.len() {
        let idx = (((c >> 24) as u8) ^ data[i]) as usize;
        c = (c << 8) ^ table[idx];
        i += 1;
    }
    c
}

fn finish_crc(mut crc: u32, len: u64, table: &[u32; 256]) -> u32 {
    let mut l = len;
    while l > 0 {
        let byte = (l & 0xff) as u8;
        let idx = (((crc >> 24) as u8) ^ byte) as usize;
        crc = (crc << 8) ^ table[idx];
        l >>= 8;
    }
    !crc
}

fn report(out: &mut dyn Sink, crc: u32, len: u64, name: Option<&[u8]>) {
    put_u64(out, crc as u64);
    out.write(b" ");
    put_u64(out, len);
    if let Some(n) = name {
        out.write(b" ");
        putb(out, n);
    }
    out.write(b"\n");
}

fn diag(out: &mut dyn Sink, name: &[u8], msg: &str) {
    puts(out, "cksum: ");
    put_filename(out, name);
    puts(out, ": ");
    puts(out, msg);
    puts(out, "\n");
}

fn hash_stdin(stdin: &mut Stdin, table: &[u32; 256], out: &mut dyn Sink, named: bool) -> bool {
    let mut crc = 0u32;
    let mut len = 0u64;
    let mut buf = [0u8; fs::IO_MAX];
    loop {
        let n = stdin.read(&mut buf);
        if n == 0 {
            break;
        }
        crc = crc_update(crc, &buf[..n], table);
        len += n as u64;
    }
    let final_crc = finish_crc(crc, len, table);
    report(out, final_crc, len, if named { Some(b"-") } else { None });
    true
}

fn hash_file(shell: &Shell, name: &[u8], table: &[u32; 256], out: &mut dyn Sink) -> bool {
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
        Some(st) if st.mode == fs::MODE_DIR => {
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
    let mut crc = 0u32;
    let mut len = 0u64;
    let mut buf = [0u8; fs::IO_MAX];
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
        crc = crc_update(crc, &buf[..r as usize], table);
        len += r as u64;
    }
    fs::close(fd);
    if ok {
        let final_crc = finish_crc(crc, len, table);
        report(out, final_crc, len, Some(name));
    }
    ok
}

pub(super) fn cmd_cksum(
    shell: &mut Shell,
    cmd: &Cmd,
    stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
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
        if !only_operands && a.len() > 2 && a[0] == b'-' && a[1] == b'-' {
            let rest = &a[2..];
            let (key, has_eq) = match rest.iter().position(|&c| c == b'=') {
                Some(k) => (&rest[..k], true),
                None => (rest, false),
            };
            let mut matched: Option<(&[u8], &str)> = None;
            let mut matches = 0usize;
            if b"help".starts_with(key) {
                matched = Some((b"help", "help"));
                matches += 1;
            }
            if b"version".starts_with(key) {
                matched = Some((b"version", "version"));
                matches += 1;
            }
            if matches > 1 {
                puts(out, "cksum: option '");
                putb(out, a);
                puts(out, "' is ambiguous; possibilities: '--help' '--version'\n");
                puts(out, "Try 'cksum --help' for more information.\n");
                return 1;
            }
            let Some((canon, name)) = matched else {
                puts(out, "cksum: unrecognized option '");
                putb(out, a);
                puts(out, "'\n");
                puts(out, "Try 'cksum --help' for more information.\n");
                return 1;
            };
            if has_eq {
                puts(out, "cksum: option '--");
                puts(out, name);
                puts(out, "' doesn't allow an argument\n");
                puts(out, "Try 'cksum --help' for more information.\n");
                return 1;
            }
            if canon == b"help" {
                out.write(CKSUM_HELP);
                return 0;
            }
            puts(out, "cksum (Novus OS nsh) 1.0\n");
            return 0;
        }
        if !only_operands && a.len() >= 2 && a[0] == b'-' {
            let ch = a[1];
            puts(out, "cksum: invalid option -- '");
            out.write(&[ch]);
            puts(out, "'\n");
            puts(out, "Try 'cksum --help' for more information.\n");
            return 1;
        }
        ops[nops] = i;
        nops += 1;
        i += 1;
    }

    let table = make_table();
    if nops == 0 {
        hash_stdin(stdin, &table, out, false);
        return 0;
    }
    let mut rc = 0i32;
    let mut k = 0usize;
    while k < nops {
        let name = cmd.argv[ops[k]];
        if name == b"-" {
            hash_stdin(stdin, &table, out, true);
        } else if !hash_file(shell, name, &table, out) {
            rc = 1;
        }
        k += 1;
    }
    rc
}
