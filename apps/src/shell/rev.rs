//! `rev`: reverse every line characterwise (util-linux compatible).
//!
//! `rev` is a small text filter used to inspect trailing characters,
//! reverse pipelines, and puzzle/golf scripts.  Like util-linux rev, all
//! operands form one continuous byte stream: the last line of one file is
//! joined with the next file if it lacks a trailing newline, `-` names standard
//! input like GNU/util-linux rev, and no operands also reads stdin.  CR is kept as part of
//! the line, so CRLF becomes `\r` + reversed text + `\n` just like util-linux.
//!
//! Lines are buffered in a 64 KiB static arena (no heap).  A longer line is
//! rejected with an explicit diagnostic instead of being silently truncated.

use core::cell::UnsafeCell;
use super::csplit::{errno_text, input_operand_path};
use super::{to_str, Cmd, Sink, Shell, Stdin, MAX_ARGS, PATH_MAX};
use crate::fs;
use crate::sys::{SVC_EACCES, SVC_ENOENT};

const REV_HELP: &str =
    "Usage: rev [options] [file ...]\n\nReverse lines characterwise.\n\nOptions:\n -h, --help     display this help\n -V, --version  display version\n\nFor more details see rev(1).\n";

const LINE_CAP: usize = 64 * 1024;

struct RevBuf {
    data: UnsafeCell<[u8; LINE_CAP]>,
}

unsafe impl Sync for RevBuf {}

static REV_BUF: RevBuf = RevBuf { data: UnsafeCell::new([0u8; LINE_CAP]) };

fn puts(out: &mut dyn Sink, s: &str) {
    out.write(s.as_bytes());
}

fn putb(out: &mut dyn Sink, b: &[u8]) {
    out.write(b);
}

fn cannot_open(out: &mut dyn Sink, name: &[u8], msg: &str) {
    puts(out, "rev: cannot open ");
    putb(out, name);
    puts(out, ": ");
    puts(out, msg);
    puts(out, "\n");
}

fn emit_reversed(out: &mut dyn Sink, len: usize) {
    let buf = unsafe { &*(REV_BUF.data.get() as *const [u8; LINE_CAP]) };
    let mut i = len;
    while i > 0 {
        i -= 1;
        out.write(&[buf[i]]);
    }
}

fn feed(chunk: &[u8], out: &mut dyn Sink, used: &mut usize, overflow: &mut bool,
        long_err: &mut bool) {
    let buf = unsafe { &mut *(REV_BUF.data.get() as *mut [u8; LINE_CAP]) };
    let mut i = 0usize;
    while i < chunk.len() {
        let b = chunk[i];
        if b == b'\n' {
            if *overflow {
                *long_err = true;
            } else {
                emit_reversed(out, *used);
                out.write(b"\n");
            }
            *used = 0;
            *overflow = false;
        } else if *used < LINE_CAP {
            buf[*used] = b;
            *used += 1;
        } else {
            *overflow = true;
        }
        i += 1;
    }
}

fn finish_line(out: &mut dyn Sink, used: &mut usize, overflow: &mut bool, long_err: &mut bool) {
    if *overflow {
        *long_err = true;
    } else if *used > 0 {
        emit_reversed(out, *used);
    }
    *used = 0;
    *overflow = false;
}

fn read_fd(fd: u64, name: &[u8], out: &mut dyn Sink, used: &mut usize,
           overflow: &mut bool, long_err: &mut bool, rc: &mut i32) {
    let mut buf = [0u8; fs::IO_MAX];
    loop {
        let r = fs::read(fd, &mut buf);
        if r < 0 {
            puts(out, "rev: ");
            putb(out, name);
            puts(out, ": read error\n");
            *rc = 1;
            break;
        }
        if r == 0 {
            break;
        }
        feed(&buf[..r as usize], out, used, overflow, long_err);
    }
}

pub(super) fn cmd_rev(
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
                puts(out, "rev: option '");
                putb(out, a);
                puts(out, "' is ambiguous; possibilities: '--version' '--help'\n");
                puts(out, "Try 'rev --help' for more information.\n");
                return 1;
            }
            let Some((canon, name)) = matched else {
                puts(out, "rev: unrecognized option '");
                putb(out, a);
                puts(out, "'\n");
                puts(out, "Try 'rev --help' for more information.\n");
                return 1;
            };
            if has_eq {
                puts(out, "rev: option '--");
                puts(out, name);
                puts(out, "' doesn't allow an argument\n");
                puts(out, "Try 'rev --help' for more information.\n");
                return 1;
            }
            if canon == b"help" {
                puts(out, REV_HELP);
                return 0;
            }
            puts(out, "rev (Novus OS nsh) 1.0\n");
            return 0;
        }
        if !only_operands && a.len() >= 2 && a[0] == b'-' {
            match a[1] {
                b'h' => {
                    puts(out, REV_HELP);
                    return 0;
                }
                b'V' => {
                    puts(out, "rev (Novus OS nsh) 1.0\n");
                    return 0;
                }
                ch => {
                    puts(out, "rev: invalid option -- '");
                    out.write(&[ch]);
                    puts(out, "'\n");
                    puts(out, "Try 'rev --help' for more information.\n");
                    return 1;
                }
            }
        }
        if nops >= MAX_ARGS {
            puts(out, "rev: too many operands\n");
            return 2;
        }
        ops[nops] = i;
        nops += 1;
        i += 1;
    }

    let mut used = 0usize;
    let mut overflow = false;
    let mut long_err = false;
    let mut rc = 0i32;
    if nops == 0 {
        let mut buf = [0u8; fs::IO_MAX];
        loop {
            let n = stdin.read(&mut buf);
            if n == 0 { break; }
            feed(&buf[..n], out, &mut used, &mut overflow, &mut long_err);
        }
        finish_line(out, &mut used, &mut overflow, &mut long_err);
    } else {
        let mut k = 0usize;
        while k < nops {
            let name = cmd.argv[ops[k]];
            if name == b"-" {
                let mut buf = [0u8; fs::IO_MAX];
                loop {
                    let n = stdin.read(&mut buf);
                    if n == 0 { break; }
                    feed(&buf[..n], out, &mut used, &mut overflow, &mut long_err);
                }
                finish_line(out, &mut used, &mut overflow, &mut long_err);
                k += 1;
                continue;
            }
            let mut abs = [0u8; PATH_MAX];
            let n = match input_operand_path(shell, name, &mut abs) {
                Ok(n) => n,
                Err(code) => {
                    cannot_open(out, name, errno_text(code));
                    rc = 1;
                    k += 1;
                    continue;
                }
            };
            let ap = to_str(&abs[..n]);
            match fs::stat(ap) {
                None => {
                    cannot_open(out, name, errno_text(SVC_ENOENT));
                    rc = 1;
                    k += 1;
                    continue;
                }
                Some(st) if st.mode == fs::MODE_DIR => {
                    puts(out, "rev: ");
                    putb(out, name);
                    puts(out, ": 0: Is a directory\n");
                    rc = 1;
                    k += 1;
                    continue;
                }
                Some(_) => {}
            }
            let fd = match fs::open(ap, false) {
                Some(f) => f,
                None => {
                    cannot_open(out, name, errno_text(SVC_EACCES));
                    rc = 1;
                    k += 1;
                    continue;
                }
            };
            read_fd(fd, name, out, &mut used, &mut overflow, &mut long_err, &mut rc);
            fs::close(fd);
            /* util-linux finishes the pending line at each file boundary:
               an unterminated last line is reversed here (without adding a
               newline), so the next file starts a new line buffer rather
               than joining onto the previous file's tail. */
            finish_line(out, &mut used, &mut overflow, &mut long_err);
            k += 1;
        }
    }
    if long_err {
        puts(out, "rev: input line too long (limit 65536 bytes)\n");
        rc = 1;
    }
    rc
}
