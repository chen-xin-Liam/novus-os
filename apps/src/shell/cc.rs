//! `cc` / `c++` shell builtin: compile C/C++ source to a native NUC image.
//!
//! Usage follows the familiar Unix driver shape:
//!     cc hello.c -o hello.nuc
//!     c++ hello.cpp -o hello.nuc
//!     ./hello.nuc
//!
//! The compiler itself lives in `cc_engine` and is shared verbatim with the
//! host self-test (`scripts/cc-selftest.rs`).

use super::{Cmd, Shell, Sink, Stdin};
use super::cc_engine::{self, compile, DiagSink, FileIo};
use crate::fs;

const SRC_CAP: usize = cc_engine::SRC_MAX;
const OUT_CAP: usize = cc_engine::OUT_MAX;

static mut SRCBUF: [u8; SRC_CAP] = [0; SRC_CAP];
static mut OUTBUF: [u8; OUT_CAP] = [0; OUT_CAP];

struct VfsIo;
impl FileIo for VfsIo {
    fn read_file(&mut self, path: &str, out: &mut [u8]) -> Option<usize> {
        read_file(path, out)
    }
}
struct SinkDiag<'a> {
    out: &'a mut dyn Sink,
}
impl<'a> DiagSink for SinkDiag<'a> {
    fn diag(&mut self, msg: &[u8]) {
        self.out.write(msg);
    }
}

fn read_file(path: &str, out: &mut [u8]) -> Option<usize> {
    let fd = fs::open(path, false)?;
    let mut total = 0usize;
    loop {
        if total >= out.len() {
            let _ = fs::close(fd);
            return Some(total);
        }
        let want = (out.len() - total).min(fs::IO_MAX);
        let n = fs::read(fd, &mut out[total..total + want]);
        if n < 0 {
            let _ = fs::close(fd);
            return None;
        }
        if n == 0 {
            break;
        }
        total += n as usize;
    }
    let _ = fs::close(fd);
    Some(total)
}

fn write_file(path: &str, data: &[u8]) -> bool {
    // Truncate first so a shorter rebuild does not leave bytes of the old
    // image at the end of the file.
    let fd = match fs::open(path, true) {
        Some(f) => f,
        None => return false,
    };
    let _ = fs::ftruncate(fd, 0);
    let ok = fs::write_all(fd, data);
    let _ = fs::close(fd);
    ok
}

fn puts(out: &mut dyn Sink, s: &[u8]) {
    out.write(s);
}

fn print_usage(out: &mut dyn Sink) {
    puts(out, b"usage: cc [options] <source.c|source.cpp> [-o output]\n\
\n\
Compile C/C++ source into a native Novus NUC executable.\n\
\n\
Options:\n\
  -o FILE         write the NUC image to FILE (default: a.out)\n\
  --version       print compiler version\n\
  -h, --help      show this help\n\
  -Wall -O* -g    accepted for Unix script compatibility\n\
\n\
Supported language: functions, int/char/long/short/unsigned/bool,\n\
pointers, one-dimensional arrays, struct/class data members, if/else,\n\
while/do/for, break/continue/return, enums, typedef, #define/#ifdef/\n\
#include \"local.h\", full integer expressions and casts.\n\
Built-in runtime: write, exit, yield, puts, putchar, printf(%d %s %c %x),\n\
strlen, strcmp, strncmp, strcpy, memset, memcpy, atoi, print_int.\n\
NUC ABI limits: single translation unit, max 6 arguments, no floating\n\
point, no member functions/templates/exceptions/STL yet.\n");
}

fn version(out: &mut dyn Sink) {
    puts(out, b"novus cc 1.0 (self-contained, NUC V1.0 x86_64)\n");
}

pub fn cmd_cc(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut input: Option<&[u8]> = None;
    let mut output: Option<&[u8]> = None;
    let mut k = 1usize;
    while k < cmd.argc {
        let a = cmd.argv[k];
        if a == b"-h" || a == b"--help" {
            print_usage(out);
            return 0;
        }
        if a == b"--version" || a == b"-V" {
            version(out);
            return 0;
        }
        if a == b"-o" {
            if k + 1 >= cmd.argc {
                puts(out, b"cc: argument to '-o' is missing\n");
                return 1;
            }
            output = Some(cmd.argv[k + 1]);
            k += 2;
            continue;
        }
        if a.len() > 2 && a[0] == b'-' && a[1] == b'o' && a != b"-o" {
            output = Some(&a[2..]);
            k += 1;
            continue;
        }
        if a == b"-c" || a == b"-S" || a == b"-E" {
            puts(out, b"cc: -c/-S/-E are not supported by the NUC driver\n");
            return 1;
        }
        if a == b"-Wall" || a == b"-Wextra" || a == b"-Werror" || a == b"-O" || a == b"-O0"
            || a == b"-O1" || a == b"-O2" || a == b"-Os" || a == b"-g" || a == b"-pipe"
            || (a.starts_with(b"-std=")) || a.starts_with(b"-W") {
            if a.starts_with(b"-W") && !(a == b"-Wall" || a == b"-Wextra" || a == b"-Werror") {
                k += 1;
                continue;
            }
            k += 1;
            continue;
        }
        if a == b"-I" || a == b"-D" || a == b"-include" {
            if k + 1 < cmd.argc { k += 2; } else { k += 1; }
            continue;
        }
        if a.starts_with(b"-I") || a.starts_with(b"-D") {
            k += 1;
            continue;
        }
        if a.len() > 1 && a[0] == b'-' {
            puts(out, b"cc: unknown option '");
            out.write(a);
            puts(out, b"'\n");
            return 1;
        }
        if input.is_some() {
            puts(out, b"cc: only one source file is supported per NUC image\n");
            return 1;
        }
        input = Some(a);
        k += 1;
    }
    let input = match input {
        Some(x) => x,
        None => {
            puts(out, b"cc: no input files\n");
            return 1;
        }
    };
    let out_arg: &[u8] = output.unwrap_or(b"a.out");
    let mut in_abs = [0u8; 256];
    let in_n = shell.abs_path(input, &mut in_abs);
    let in_path = match core::str::from_utf8(&in_abs[..in_n]) {
        Ok(s) => s,
        Err(_) => {
            puts(out, b"cc: invalid source path\n");
            return 1;
        }
    };
    let mut out_abs = [0u8; 256];
    let out_n = shell.abs_path(out_arg, &mut out_abs);
    let out_path = match core::str::from_utf8(&out_abs[..out_n]) {
        Ok(s) => s,
        Err(_) => {
            puts(out, b"cc: invalid output path\n");
            return 1;
        }
    };
    let src = unsafe { &mut *core::ptr::addr_of_mut!(SRCBUF) };
    let srclen = match read_file(in_path, src) {
        Some(n) if n > 0 => n,
        Some(_) => {
            puts(out, b"cc: input file is empty\n");
            return 1;
        }
        None => {
            puts(out, b"cc: cannot read '");
            out.write(input);
            puts(out, b"'\n");
            return 1;
        }
    };
    let obuf = unsafe { &mut *core::ptr::addr_of_mut!(OUTBUF) };
    let mut io = VfsIo;
    let mut diag = SinkDiag { out };
    match compile(in_abs[..in_n].as_ref(), &src[..srclen], &mut io, 2, obuf, &mut diag) {
        Some(n) => {
            if !write_file(out_path, &obuf[..n]) {
                puts(diag.out, b"cc: cannot write '");
                diag.out.write(out_arg);
                puts(diag.out, b"'\n");
                return 1;
            }
            0
        }
        None => 1,
    }
}
