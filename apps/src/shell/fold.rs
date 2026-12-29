//! `fold`: wrap input lines to a fixed width.
//!
//! Streaming implementation: bytes are emitted as soon as a segment reaches
//! the requested width. In column mode tabs advance to the next multiple of
//! 8, backspace moves one column back and carriage return resets to column
//! 0; `-b` counts raw bytes instead. With `-s`, a segment breaks after the
//! last blank (space or tab) that fits.
//!
//! Each input file is an independent stream, like GNU fold: an unterminated
//! final line from one file is flushed without a newline before the next
//! file starts. Long options accept unique prefixes and `--help`/`--version`
//! bypass input processing.

use super::cut::put_filename;
use super::{to_str, Cmd, Sink, Shell, Stdin, PATH_MAX};
use crate::fs;
use core::cell::UnsafeCell;

const FOLD_TRY: &[u8] = b"Try 'fold --help' for more information.\n";
const FOLD_HELP: &[u8] = b"Usage: fold [OPTION]... [FILE]...\nWrap input lines in each FILE, writing to standard output.\n\nWith no FILE, or when FILE is -, read standard input.\n\nMandatory arguments to long options are mandatory for short options too.\n  -b, --bytes         count bytes rather than columns\n  -s, --spaces        break at spaces\n  -w, --width=WIDTH   use WIDTH columns instead of 80\n      --help     display this help and exit\n      --version  output version information and exit\n\nGNU coreutils online help: <https://www.gnu.org/software/coreutils/>\nReport any translation bugs to <https://translationproject.org/team/>\nFull documentation <https://www.gnu.org/software/coreutils/fold>\nor available locally via: info '(coreutils) fold invocation'\n";

/// GNU accepts widths up to SIZE_MAX - TAB_WIDTH - 1 (`xdectoumax`).
const MAX_WIDTH: u64 = u64::MAX - 9;
/// GNU's `fold -s` keeps bytes after the last blank in a growable heap
/// buffer.  This no-heap implementation uses a static tail arena instead;
/// bytes before/through the last blank stream out immediately.
const TAIL_CAP: usize = 256 * 1024;
struct FoldTail(UnsafeCell<[u8; TAIL_CAP]>);
unsafe impl Sync for FoldTail {}
static FOLD_TAIL: FoldTail = FoldTail(UnsafeCell::new([0u8; TAIL_CAP]));

/// GNU long options, in table order.  Unique prefixes are accepted.
const LONG_OPTS: [&[u8]; 5] = [b"bytes", b"spaces", b"width", b"help", b"version"];

fn resolve_long(name: &[u8]) -> Option<&'static [u8]> {
    if name.is_empty() {
        return None;
    }
    let mut found: Option<&'static [u8]> = None;
    let mut k = 0usize;
    while k < LONG_OPTS.len() {
        let cand = LONG_OPTS[k];
        if cand.starts_with(name) {
            if found.is_some() {
                return None;
            }
            found = Some(cand);
        }
        k += 1;
    }
    found
}

struct Folder<'a> {
    width: u64,
    byte_mode: bool,
    break_spaces: bool,
    tail: &'a mut [u8],
    tail_len: usize,
    col: u64,
    has_line: bool,
    have_blank: bool,
    too_long: bool,
}

fn puts(out: &mut dyn Sink, s: &str) {
    out.write(s.as_bytes());
}

fn putb(out: &mut dyn Sink, b: &[u8]) {
    out.write(b);
}

fn advance(col: u64, b: u8, byte_mode: bool) -> u64 {
    if byte_mode {
        return col.saturating_add(1);
    }
    match b {
        b'\t' => (col / 8).saturating_add(1).saturating_mul(8),
        b'\x08' => col.saturating_sub(1),
        b'\r' => 0,
        _ => col.saturating_add(1),
    }
}

impl<'a> Folder<'a> {
    fn reset_line(&mut self) {
        self.col = 0;
        self.has_line = false;
        self.have_blank = false;
        self.tail_len = 0;
    }

    fn flush_tail(&mut self, out: &mut dyn Sink) {
        if self.tail_len > 0 {
            putb(out, &self.tail[..self.tail_len]);
            self.tail_len = 0;
        }
    }

    fn append_fits(&mut self, out: &mut dyn Sink, b: u8) {
        if self.break_spaces && (b == b' ' || b == b'\t') {
            self.flush_tail(out);
            out.write(&[b]);
            self.have_blank = true;
        } else if self.break_spaces && self.have_blank {
            if self.tail_len >= self.tail.len() {
                self.too_long = true;
                return;
            }
            self.tail[self.tail_len] = b;
            self.tail_len += 1;
        } else {
            out.write(&[b]);
        }
    }

    /// GNU break-at-last-blank: emit the newline marking the break, then
    /// replay the buffered bytes after that blank on the new line.  The
    /// buffered bytes contain no blanks, so they can stream out immediately.
    fn replay_tail(&mut self, out: &mut dyn Sink) {
        let n = self.tail_len;
        let mut col = 0u64;
        let mut k = 0usize;
        while k < n {
            col = advance(col, self.tail[k], self.byte_mode);
            k += 1;
        }
        if n > 0 {
            putb(out, &self.tail[..n]);
        }
        self.tail_len = 0;
        self.col = col;
        self.has_line = n > 0;
        self.have_blank = false;
    }

    /// Finish one input stream.  Like GNU fold, a partial trailing line is
    /// emitted without adding a newline and without carrying bytes into the
    /// next file.
    fn finish_stream(&mut self, out: &mut dyn Sink) {
        self.flush_tail(out);
        self.reset_line();
    }

    fn feed_byte(&mut self, out: &mut dyn Sink, b: u8) {
        if b == b'\n' {
            self.flush_tail(out);
            out.write(b"\n");
            self.reset_line();
            return;
        }
        loop {
            let next = advance(self.col, b, self.byte_mode);
            if next > self.width {
                if self.break_spaces && self.have_blank {
                    out.write(b"\n");
                    self.replay_tail(out);
                    continue;
                }
                if self.has_line {
                    out.write(b"\n");
                    self.reset_line();
                    continue;
                }
                /* GNU appends a single over-wide character (e.g. a tab from
                   column 0 with width < 8) instead of looping forever. */
                self.col = next;
                self.has_line = true;
                self.append_fits(out, b);
                return;
            }
            self.col = next;
            self.has_line = true;
            self.append_fits(out, b);
            return;
        }
    }

    fn feed(&mut self, out: &mut dyn Sink, data: &[u8]) -> bool {
        for &b in data.iter() {
            if self.too_long {
                return false;
            }
            self.feed_byte(out, b);
        }
        !self.too_long
    }
}

fn fold_read(folder: &mut Folder<'_>, fd: u64, out: &mut dyn Sink) -> i32 {
    let mut buf = [0u8; 4096];
    loop {
        let r = fs::read(fd, &mut buf);
        if r < 0 {
            puts(out, "fold: read error\n");
            return 1;
        }
        if r == 0 {
            return 0;
        }
        if !folder.feed(out, &buf[..r as usize]) {
            folder.reset_line();
            puts(out, "fold: line too long (limit 262144 bytes)\n");
            return 1;
        }
    }
}

fn fold_stdin(stdin: &mut Stdin, folder: &mut Folder<'_>, out: &mut dyn Sink) -> i32 {
    let mut buf = [0u8; 4096];
    loop {
        let n = stdin.read(&mut buf);
        if n == 0 {
            return 0;
        }
        if !folder.feed(out, &buf[..n]) {
            folder.reset_line();
            puts(out, "fold: line too long (limit 262144 bytes)\n");
            return 1;
        }
    }
}

enum WidthErr {
    Invalid,
    Range,
    Overflow,
}

/// Parse a `--width`/`-w` argument like GNU's xstrtoumax call: leading ASCII
/// whitespace and one optional `+` are accepted; trailing text, a sign or an
/// empty value is invalid.  Zero reports the ERANGE diagnostic, while values
/// beyond SIZE_MAX - 9 print the overflow diagnostic.
fn parse_width(s: &[u8]) -> Result<u64, WidthErr> {
    let mut i = 0usize;
    while i < s.len() && (s[i] == b' ' || s[i] == b'\t' || s[i] == b'\n'
        || s[i] == b'\r' || s[i] == b'\x0b' || s[i] == b'\x0c')
    {
        i += 1;
    }
    if i < s.len() && s[i] == b'+' {
        i += 1;
    }
    if i >= s.len() {
        return Err(WidthErr::Invalid);
    }
    let mut v: u128 = 0;
    let mut overflow = false;
    while i < s.len() {
        let b = s[i];
        if b < b'0' || b > b'9' {
            return Err(WidthErr::Invalid);
        }
        if !overflow {
            v = v * 10 + (b - b'0') as u128;
            if v > MAX_WIDTH as u128 {
                overflow = true;
            }
        }
        i += 1;
    }
    if overflow {
        return Err(WidthErr::Overflow);
    }
    if v == 0 {
        return Err(WidthErr::Range);
    }
    Ok(v as u64)
}

fn bad_width(out: &mut dyn Sink, val: &[u8], err: WidthErr) {
    puts(out, "fold: invalid number of columns: '");
    putb(out, val);
    puts(out, "'");
    match err {
        WidthErr::Range => puts(out, ": Numerical result out of range"),
        WidthErr::Overflow => puts(out, ": Value too large for defined data type"),
        WidthErr::Invalid => {}
    }
    puts(out, "\n");
}

fn fold_file_error(out: &mut dyn Sink, name: &[u8], msg: &str) {
    puts(out, "fold: ");
    put_filename(out, name);
    puts(out, ": ");
    puts(out, msg);
    puts(out, "\n");
}

pub(super) fn cmd_fold(
    shell: &mut Shell,
    cmd: &Cmd,
    stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    let mut width: u64 = 80;
    let mut byte_mode = false;
    let mut break_spaces = false;
    let mut help = false;
    let mut version = false;
    let mut files: [&[u8]; 64] = [b""; 64];
    let mut nfiles = 0usize;
    let mut i = 1usize;
    let mut only_operands = false;
    while i < cmd.argc {
        let a = cmd.argv[i];
        if !only_operands && a == b"--" {
            only_operands = true;
            i += 1;
            continue;
        }
        if !only_operands && a.len() > 2 && a[0] == b'-' && a[1] == b'-' {
            let body = &a[2..];
            let mut eq_at = None;
            let mut k = 0;
            while k < body.len() {
                if body[k] == b'=' {
                    eq_at = Some(k);
                    break;
                }
                k += 1;
            }
            let name: &[u8] = match eq_at {
                Some(k) => &body[..k],
                None => body,
            };
            let eq: Option<&[u8]> = match eq_at {
                Some(k) => Some(&body[k + 1..]),
                None => None,
            };
            if name.is_empty() {
                puts(out, "fold: option '");
                putb(out, a);
                puts(out, "' is ambiguous; possibilities: '--bytes' '--spaces' '--width' '--help' '--version'\n");
                out.write(FOLD_TRY);
                return 1;
            }
            let canon = match resolve_long(name) {
                Some(c) => c,
                None => {
                    puts(out, "fold: unrecognized option '");
                    putb(out, a);
                    puts(out, "'\n");
                    out.write(FOLD_TRY);
                    return 1;
                }
            };
            if canon == b"bytes" || canon == b"spaces" || canon == b"help" || canon == b"version" {
                if eq.is_some() {
                    puts(out, "fold: option '--");
                    putb(out, canon);
                    puts(out, "' doesn't allow an argument\n");
                    out.write(FOLD_TRY);
                    return 1;
                }
                if canon == b"bytes" {
                    byte_mode = true;
                } else if canon == b"spaces" {
                    break_spaces = true;
                } else if canon == b"help" {
                    help = true;
                } else {
                    version = true;
                }
            } else {
                let val: &[u8];
                if let Some(v) = eq {
                    val = v;
                } else if i + 1 < cmd.argc {
                    i += 1;
                    val = cmd.argv[i];
                } else {
                    puts(out, "fold: option '--width' requires an argument\n");
                    out.write(FOLD_TRY);
                    return 1;
                }
                match parse_width(val) {
                    Ok(v) => width = v,
                    Err(e) => {
                        bad_width(out, val, e);
                        return 1;
                    }
                }
            }
            i += 1;
            continue;
        }
        if !only_operands && a.len() >= 2 && a[0] == b'-' {
            let mut j = 1usize;
            while j < a.len() {
                let ch = a[j];
                match ch {
                    b'b' => {
                        byte_mode = true;
                        j += 1;
                    }
                    b's' => {
                        break_spaces = true;
                        j += 1;
                    }
                    b'w' => {
                        let val: &[u8];
                        if j + 1 < a.len() {
                            val = &a[j + 1..];
                        } else if i + 1 < cmd.argc {
                            i += 1;
                            val = cmd.argv[i];
                        } else {
                            puts(out, "fold: option requires an argument -- 'w'\n");
                            out.write(FOLD_TRY);
                            return 1;
                        }
                        match parse_width(val) {
                            Ok(v) => width = v,
                            Err(e) => {
                                bad_width(out, val, e);
                                return 1;
                            }
                        }
                        j = a.len();
                    }
                    b'0'..=b'9' => {
                        /* Obsolete GNU form: -N means -wN, but any suffix
                           after the digit is part of the width argument
                           (e.g. -23 -> width 23, -1s -> invalid '1s'). */
                        let val = &a[j..];
                        match parse_width(val) {
                            Ok(v) => width = v,
                            Err(e) => {
                                bad_width(out, val, e);
                                return 1;
                            }
                        }
                        j = a.len();
                    }
                    _ => {
                        puts(out, "fold: invalid option -- '");
                        out.write(&[ch]);
                        puts(out, "'\n");
                        out.write(FOLD_TRY);
                        return 1;
                    }
                }
            }
            i += 1;
            continue;
        }
        if nfiles >= files.len() {
            puts(out, "fold: too many files\n");
            return 1;
        }
        files[nfiles] = a;
        nfiles += 1;
        i += 1;
    }

    if help {
        out.write(FOLD_HELP);
        return 0;
    }
    if version {
        puts(out, "fold (Novus OS nsh) 1.0\n");
        return 0;
    }

    let tail = unsafe { &mut *FOLD_TAIL.0.get() };
    let mut folder = Folder {
        width,
        byte_mode,
        break_spaces,
        tail,
        tail_len: 0,
        col: 0,
        has_line: false,
        have_blank: false,
        too_long: false,
    };
    if nfiles == 0 {
        let rc = fold_stdin(stdin, &mut folder, out);
        if rc == 0 {
            folder.finish_stream(out);
        }
        return rc;
    }
    let mut status = 0;
    let mut k = 0usize;
    while k < nfiles {
        let a = files[k];
        if a == b"-" {
            let rc = fold_stdin(stdin, &mut folder, out);
            if rc != 0 {
                status = rc;
            }
            folder.finish_stream(out);
            k += 1;
            continue;
        }
        if a.is_empty() {
            fold_file_error(out, a, "No such file or directory");
            status = 1;
            k += 1;
            continue;
        }
        let mut abs = [0u8; PATH_MAX];
        let n = shell.abs_path(a, &mut abs);
        if n == 0 {
            puts(out, "fold: bad path\n");
            status = 1;
            k += 1;
            continue;
        }
        let ap = to_str(&abs[..n]);
        match fs::stat(ap) {
            Some(st) if st.mode == fs::MODE_DIR => {
                fold_file_error(out, a, "Is a directory");
                status = 1;
                k += 1;
                continue;
            }
            None => {
                fold_file_error(out, a, "No such file or directory");
                status = 1;
                k += 1;
                continue;
            }
            Some(_) => {}
        }
        let fd = match fs::open(ap, false) {
            Some(f) => f,
            None => {
                fold_file_error(out, a, "No such file or directory");
                status = 1;
                k += 1;
                continue;
            }
        };
        let rc = fold_read(&mut folder, fd, out);
        fs::close(fd);
        folder.finish_stream(out);
        if rc != 0 {
            status = rc;
        }
        k += 1;
    }
    status
}
