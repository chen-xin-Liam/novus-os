//! `paste`: merge lines of files side by side or one file after another.
//!
//! nsh had no `paste` builtin, so the usual cut/join style pipelines failed
//! with "paste: command not found". Parallel mode reads one record from every
//! input per output record and separates fields with a cycled delimiter list
//! (TAB by default); `-s` serial mode joins all records of each file into one
//! output line; `-z` switches both the input record delimiter and the output
//! terminator to NUL. Records are streamed a chunk at a time, so line length
//! is not capped by an internal buffer.

use super::{to_str, Cmd, Sink, Shell, Stdin, MAX_ARGS, PATH_MAX};
use crate::fs;

const PASTE_TRY: &[u8] = b"Try 'paste --help' for more information.\n";
const PASTE_HELP_USAGE: &[u8] = b"Usage: paste [OPTION]... [FILE]...
Write lines consisting of the sequentially corresponding lines from
each FILE, separated by TABs, to standard output.

With no FILE, or when FILE is -, read standard input.

Mandatory arguments to long options are mandatory for short options too.
  -d, --delimiters=LIST   reuse characters from LIST instead of TABs
  -s, --serial            paste one file at a time instead of in parallel
  -z, --zero-terminated    line delimiter is NUL, not newline
      --help     display this help and exit
      --version  output version information and exit

GNU coreutils online help: <https://www.gnu.org/software/coreutils/>
Report any translation bugs to <https://translationproject.org/team/>
Full documentation <https://www.gnu.org/software/coreutils/paste>
or available locally via: info '(coreutils) paste invocation'
";
const LONG_OPTS: [&[u8]; 5] = [
    b"delimiters", b"serial", b"zero-terminated", b"help", b"version",
];
/* GNU longopts declaration order, used for ambiguous-option listings. */
const LONG_DISPLAY_ORDER: [usize; 5] = [1, 0, 2, 3, 4];

fn resolve_long(name: &[u8]) -> i32 {
    let mut found = -1i32;
    let mut k = 0usize;
    while k < LONG_OPTS.len() {
        let m = LONG_OPTS[k];
        if name.len() <= m.len() && &m[..name.len()] == name {
            if found >= 0 {
                return -2;
            }
            found = k as i32;
        }
        k += 1;
    }
    found
}
const IO_BUF: usize = 256;
const DELIM_MAX: usize = 256;
const MAX_SLOTS: usize = MAX_ARGS;

#[derive(Clone, Copy)]
struct Delims {
    /* -1 is an empty delimiter (`\0`), otherwise the byte itself. */
    items: [i16; DELIM_MAX],
    len: usize,
}

impl Delims {
    fn tab() -> Delims {
        let mut d = Delims { items: [-1; DELIM_MAX], len: 1 };
        d.items[0] = b'\t' as i16;
        d
    }

    fn byte(&self, index: usize) -> Option<u8> {
        if self.len == 0 {
            return None;
        }
        let v = self.items[index % self.len];
        if v >= 0 { Some(v as u8) } else { None }
    }

    fn emit(&self, out: &mut dyn Sink, index: usize) {
        if let Some(b) = self.byte(index) {
            out.write(&[b]);
        }
    }
}

fn puts(out: &mut dyn Sink, s: &str) {
    out.write(s.as_bytes());
}

fn putb(out: &mut dyn Sink, b: &[u8]) {
    out.write(b);
}

/// GNU `quotef()` for operand diagnostics.
fn put_operand(out: &mut dyn Sink, name: &[u8]) {
    super::cut::put_filename(out, name);
}

fn operand_error(out: &mut dyn Sink, name: &[u8], detail: &[u8]) {
    puts(out, "paste: ");
    put_operand(out, name);
    putb(out, detail);
}

/// GNU `quotearg_n_style_colon(0, c_maybe_quoting_style, delim)` used by the
/// trailing-backslash diagnostic: leave ordinary text bare, but switch to
/// double quotes (with C escapes/octal bytes) when a colon, quote or
/// non-printable byte makes the value ambiguous.
fn put_delim_quoted(out: &mut dyn Sink, b: &[u8]) {
    let mut force = b.is_empty();
    for &c in b {
        if c < 0x20 || c >= 0x7f || c == b'"' || c == b':' {
            force = true;
        }
    }
    if !force {
        out.write(b);
        return;
    }
    out.write(b"\"");
    for &c in b {
        match c {
            b'"' => out.write(b"\\\""),
            b'\\' => out.write(b"\\\\"),
            0x07 => out.write(b"\\a"),
            0x08 => out.write(b"\\b"),
            b'\t' => out.write(b"\\t"),
            b'\n' => out.write(b"\\n"),
            0x0b => out.write(b"\\v"),
            0x0c => out.write(b"\\f"),
            b'\r' => out.write(b"\\r"),
            0x20..=0x7e => out.write(&[c]),
            _ => {
                out.write(b"\\");
                out.write(&[b'0' + (c >> 6), b'0' + ((c >> 3) & 7), b'0' + (c & 7)]);
            }
        }
    }
    out.write(b"\"");
}



/// Decode GNU paste's `-d` list. A backslash escapes the next byte; the
/// caret-style names map to control bytes and `\0` is the empty delimiter.
/// A trailing unescaped backslash is an error, as in GNU paste. An empty
/// list is valid and produces no separator bytes at all.
fn parse_delims(arg: &[u8], out: &mut dyn Sink) -> Result<Delims, i32> {
    let mut d = Delims { items: [-1; DELIM_MAX], len: 0 };
    let mut i = 0usize;
    while i < arg.len() {
        let b = arg[i];
        if b == b'\\' {
            i += 1;
            if i >= arg.len() {
                puts(out, "paste: delimiter list ends with an unescaped backslash: ");
                put_delim_quoted(out, arg);
                out.write(b"\n");
                return Err(1);
            }
            let c = arg[i];
            let v: i16 = match c {
                b'0' => -1,
                b'n' => b'\n' as i16,
                b't' => b'\t' as i16,
                b'\\' => b'\\' as i16,
                b'b' => 0x08,
                b'f' => 0x0c,
                b'r' => b'\r' as i16,
                b'v' => 0x0b,
                other => other as i16,
            };
            if d.len >= DELIM_MAX {
                puts(out, "paste: delimiter list is too long\n");
                return Err(1);
            }
            d.items[d.len] = v;
            d.len += 1;
            i += 1;
        } else {
            if d.len >= DELIM_MAX {
                puts(out, "paste: delimiter list is too long\n");
                return Err(1);
            }
            d.items[d.len] = b as i16;
            d.len += 1;
            i += 1;
        }
    }
    Ok(d)
}

/// A buffered byte reader for a regular file descriptor. Keeping the read
/// window small bounds stack use when many files are pasted together, while
/// still avoiding a syscall per byte.
struct FileReader {
    fd: u64,
    buf: [u8; IO_BUF],
    pos: usize,
    len: usize,
    eof: bool,
    err: bool,
}

impl FileReader {
    fn new(fd: u64) -> FileReader {
        FileReader {
            fd,
            buf: [0u8; IO_BUF],
            pos: 0,
            len: 0,
            eof: false,
            err: false,
        }
    }

    /// True when at least one byte (possibly the record delimiter itself) is
    /// buffered. Sets `err` on a negative read.
    fn ensure(&mut self) -> bool {
        while self.pos == self.len {
            if self.eof {
                return false;
            }
            let r = fs::read(self.fd, &mut self.buf);
            if r < 0 {
                self.err = true;
                self.eof = true;
                return false;
            }
            if r == 0 {
                self.eof = true;
                return false;
            }
            self.pos = 0;
            self.len = r as usize;
        }
        true
    }

    /// 1 when a record exists (even an empty one), 0 at EOF, -1 on error.
    fn has_record(&mut self) -> i32 {
        if self.ensure() {
            1
        } else if self.err {
            -1
        } else {
            0
        }
    }

    /// Copy one record's bytes to `out` (not including its delimiter).
    fn copy_record(&mut self, out: &mut dyn Sink, rec: u8) -> i32 {
        loop {
            if !self.ensure() {
                return if self.err { -1 } else { 0 };
            }
            while self.pos < self.len {
                let b = self.buf[self.pos];
                self.pos += 1;
                if b == rec {
                    return 0;
                }
                out.write(&[b]);
            }
        }
    }
}

/// Buffered record reader over the shell's already supplied standard input.
struct StdinReader<'a> {
    src: &'a mut Stdin,
    buf: [u8; IO_BUF],
    pos: usize,
    len: usize,
    eof: bool,
}

impl<'a> StdinReader<'a> {
    fn new(src: &'a mut Stdin) -> StdinReader<'a> {
        StdinReader { src, buf: [0u8; IO_BUF], pos: 0, len: 0, eof: false }
    }

    fn ensure(&mut self) -> bool {
        while self.pos == self.len {
            if self.eof {
                return false;
            }
            let n = self.src.read(&mut self.buf);
            if n == 0 {
                self.eof = true;
                return false;
            }
            self.pos = 0;
            self.len = n;
        }
        true
    }

    fn has_record(&mut self) -> i32 {
        if self.ensure() { 1 } else { 0 }
    }

    fn copy_record(&mut self, out: &mut dyn Sink, rec: u8) -> i32 {
        loop {
            if !self.ensure() {
                return 0;
            }
            while self.pos < self.len {
                let b = self.buf[self.pos];
                self.pos += 1;
                if b == rec {
                    return 0;
                }
                out.write(&[b]);
            }
        }
    }
}

fn read_stdin_serial(stdin: &mut Stdin, delims: &Delims, rec: u8,
                     out: &mut dyn Sink) -> i32 {
    let mut r = StdinReader::new(stdin);
    let mut first = true;
    let mut sep = 0usize;
    loop {
        let has = r.has_record();
        if has < 0 {
            puts(out, "paste: read error\n");
            return 1;
        }
        if has == 0 {
            break;
        }
        if !first {
            delims.emit(out, sep);
            sep += 1;
        }
        if r.copy_record(out, rec) < 0 {
            puts(out, "paste: read error\n");
            return 1;
        }
        first = false;
    }
    out.write(&[rec]);
    0
}

/// Open one operand for serial mode and join its records, then emit one
/// terminating record byte even for an empty file (GNU paste does this).
fn paste_serial_file(shell: &mut Shell, arg: &[u8], delims: &Delims, rec: u8,
                     out: &mut dyn Sink) -> i32 {
    if arg.is_empty() {
        operand_error(out, arg, b": No such file or directory\n");
        return 1;
    }
    let mut abs = [0u8; PATH_MAX];
    let n = shell.abs_path(arg, &mut abs);
    if n == 0 {
        puts(out, "paste: bad path\n");
        return 1;
    }
    let ap = to_str(&abs[..n]);
    match fs::stat(ap) {
        Some(st) if st.mode == fs::MODE_DIR => {
            /* GNU fopen() succeeds on a directory; getc() then fails with
             * EISDIR, after which serial paste still emits the record
             * terminator before reporting the error. */
            out.write(&[rec]);
            operand_error(out, arg, b": Is a directory\n");
            return 1;
        }
        None => {
            operand_error(out, arg, b": No such file or directory\n");
            return 1;
        }
        Some(_) => {}
    }
    let fd = match fs::open(ap, false) {
        Some(f) => f,
        None => {
            operand_error(out, arg, b": No such file or directory\n");
            return 1;
        }
    };
    let mut r = FileReader::new(fd);
    let mut first = true;
    let mut sep = 0usize;
    let mut rc = 0;
    loop {
        let has = r.has_record();
        if has < 0 {
            puts(out, "paste: read error\n");
            rc = 1;
            break;
        }
        if has == 0 {
            break;
        }
        if !first {
            delims.emit(out, sep);
            sep += 1;
        }
        if r.copy_record(out, rec) < 0 {
            puts(out, "paste: read error\n");
            rc = 1;
            break;
        }
        first = false;
    }
    fs::close(fd);
    if rc == 0 {
        out.write(&[rec]);
    }
    rc
}

pub(super) fn cmd_paste(
    shell: &mut Shell,
    cmd: &Cmd,
    stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    let mut delims = Delims::tab();
    let mut serial = false;
    let mut zero = false;
    let mut files: [&[u8]; MAX_SLOTS] = [b""; MAX_SLOTS];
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
            let mut k = 0usize;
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
            let which_num = resolve_long(name);
            if which_num == -2 {
                puts(out, "paste: option '");
                putb(out, a);
                puts(out, "' is ambiguous; possibilities:");
                let mut q = 0usize;
                while q < LONG_DISPLAY_ORDER.len() {
                    puts(out, " '--");
                    putb(out, LONG_OPTS[LONG_DISPLAY_ORDER[q]]);
                    puts(out, "'");
                    q += 1;
                }
                out.write(b"\n");
                out.write(PASTE_TRY);
                return 1;
            }
            let which = if which_num >= 0 {
                which_num as usize
            } else {
                puts(out, "paste: unrecognized option '");
                putb(out, a);
                puts(out, "'\n");
                out.write(PASTE_TRY);
                return 1;
            };
            let canon = LONG_OPTS[which];
            if which == 0 {
                let val: &[u8];
                if let Some(v) = eq {
                    val = v;
                } else if i + 1 < cmd.argc {
                    i += 1;
                    val = cmd.argv[i];
                } else {
                    puts(out, "paste: option '--");
                    putb(out, canon);
                    puts(out, "' requires an argument\n");
                    out.write(PASTE_TRY);
                    return 1;
                }
                match parse_delims(val, out) {
                    Ok(d) => delims = d,
                    Err(rc) => return rc,
                }
            } else if which == 3 || which == 4 {
                if eq.is_some() {
                    puts(out, "paste: option '--");
                    putb(out, canon);
                    puts(out, "' doesn't allow an argument\n");
                    out.write(PASTE_TRY);
                    return 1;
                }
                if which == 3 {
                    out.write(PASTE_HELP_USAGE);
                } else {
                    puts(out, "paste (Novus OS nsh) 1.0\n");
                }
                return 0;
            } else {
                if eq.is_some() {
                    puts(out, "paste: option '--");
                    putb(out, canon);
                    puts(out, "' doesn't allow an argument\n");
                    out.write(PASTE_TRY);
                    return 1;
                }
                if which == 1 {
                    serial = true;
                } else {
                    zero = true;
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
                    b's' => {
                        serial = true;
                        j += 1;
                    }
                    b'z' => {
                        zero = true;
                        j += 1;
                    }
                    b'd' => {
                        let val: &[u8];
                        if j + 1 < a.len() {
                            val = &a[j + 1..];
                        } else if i + 1 < cmd.argc {
                            i += 1;
                            val = cmd.argv[i];
                        } else {
                            puts(out, "paste: option requires an argument -- 'd'\n");
                            out.write(PASTE_TRY);
                            return 1;
                        }
                        match parse_delims(val, out) {
                            Ok(d) => delims = d,
                            Err(rc) => return rc,
                        }
                        j = a.len();
                    }
                    _ => {
                        puts(out, "paste: invalid option -- '");
                        out.write(&[ch]);
                        puts(out, "'\n");
                        out.write(PASTE_TRY);
                        return 1;
                    }
                }
            }
            i += 1;
            continue;
        }
        if nfiles >= files.len() {
            puts(out, "paste: too many files\n");
            return 1;
        }
        files[nfiles] = a;
        nfiles += 1;
        i += 1;
    }

    let rec: u8 = if zero { 0 } else { b'\n' };

    if serial {
        if nfiles == 0 {
            return read_stdin_serial(stdin, &delims, rec, out);
        }
        let mut status = 0;
        let mut k = 0usize;
        while k < nfiles {
            let a = files[k];
            if a == b"-" {
                let rc = read_stdin_serial(stdin, &delims, rec, out);
                if rc != 0 {
                    status = rc;
                }
            } else {
                let rc = paste_serial_file(shell, a, &delims, rec, out);
                if rc != 0 {
                    status = rc;
                }
            }
            k += 1;
        }
        return status;
    }

    /* Parallel mode: every operand is opened first. A missing file makes GNU
     * paste emit nothing at all, so validation happens before the first output
     * row rather than halfway through the table. */
    /* 0 stdin, 1 open file, 2 directory awaiting its first read error,
     * 3 closed (EOF or failed). */
    let mut slots: [u8; MAX_SLOTS] = [0u8; MAX_SLOTS];
    let mut fds: [u64; MAX_SLOTS] = [0u64; MAX_SLOTS];
    let mut slot_n = nfiles;
    if slot_n == 0 {
        slots[0] = 0;
        slot_n = 1;
    } else {
        let mut k = 0usize;
        while k < slot_n {
            let a = files[k];
            if a == b"-" {
                slots[k] = 0;
            } else {
                if a.is_empty() {
                    operand_error(out, a, b": No such file or directory\n");
                    let mut c = 0usize;
                    while c < k {
                        if slots[c] == 1 { fs::close(fds[c]); }
                        c += 1;
                    }
                    return 1;
                }
                let mut abs = [0u8; PATH_MAX];
                let n = shell.abs_path(a, &mut abs);
                if n == 0 {
                    puts(out, "paste: bad path\n");
                    let mut c = 0usize;
                    while c < k {
                        if slots[c] == 1 {
                            fs::close(fds[c]);
                        }
                        c += 1;
                    }
                    return 1;
                }
                let ap = to_str(&abs[..n]);
                match fs::stat(ap) {
                    Some(st) if st.mode == fs::MODE_DIR => {
                        /* GNU fopen() opens a directory and only reports
                         * EISDIR when getc() is first attempted mid-table. */
                        slots[k] = 2;
                    }
                    None => {
                        operand_error(out, a, b": No such file or directory\n");
                        let mut c = 0usize;
                        while c < k {
                            if slots[c] == 1 {
                                fs::close(fds[c]);
                            }
                            c += 1;
                        }
                        return 1;
                    }
                    Some(_) => match fs::open(ap, false) {
                        Some(fd) => {
                            slots[k] = 1;
                            fds[k] = fd;
                        }
                        None => {
                            operand_error(out, a, b": No such file or directory\n");
                            let mut c = 0usize;
                            while c < k {
                                if slots[c] == 1 {
                                    fs::close(fds[c]);
                                }
                                c += 1;
                            }
                            return 1;
                        }
                    },
                }
            }
            k += 1;
        }
    }
    let mut readers: [FileReader; MAX_SLOTS] =
        core::array::from_fn(|_| FileReader::new(0));
    let mut c = 0usize;
    while c < slot_n {
        if slots[c] == 1 {
            readers[c] = FileReader::new(fds[c]);
        }
        c += 1;
    }
    let mut sin = StdinReader::new(stdin);
    let mut status = 0;
    let mut files_open = slot_n;

    /* Mirrors GNU paste_parallel's row loop: delimiters for closed or missing
     * columns are buffered until the next field actually provides data, and
     * errors are emitted at the exact point getc() would encounter them. */
    while files_open > 0 {
        let mut somedone = false;
        let mut delim_index = 0usize;
        let mut saved: [u8; MAX_SLOTS] = [0u8; MAX_SLOTS];
        let mut saved_len = 0usize;
        let mut k = 0usize;
        while k < slot_n && files_open > 0 {
            let mut sometodo = false;
            if slots[k] == 1 || slots[k] == 0 {
                let has = if slots[k] == 0 {
                    sin.has_record()
                } else {
                    readers[k].has_record()
                };
                if has > 0 {
                    sometodo = true;
                    if saved_len > 0 {
                        out.write(&saved[..saved_len]);
                        saved_len = 0;
                    }
                    let rc = if slots[k] == 0 {
                        sin.copy_record(out, rec)
                    } else {
                        readers[k].copy_record(out, rec)
                    };
                    if rc < 0 {
                        puts(out, "paste: read error\n");
                        status = 1;
                    }
                } else {
                    if has < 0 {
                        puts(out, "paste: read error\n");
                        status = 1;
                    }
                    if slots[k] == 1 {
                        fs::close(fds[k]);
                    }
                    slots[k] = 3;
                    files_open -= 1;
                }
            } else if slots[k] == 2 {
                operand_error(out, files[k], b": Is a directory\n");
                status = 1;
                slots[k] = 3;
                files_open -= 1;
            }

            if !sometodo {
                if k + 1 == slot_n {
                    if somedone {
                        if saved_len > 0 {
                            out.write(&saved[..saved_len]);
                            saved_len = 0;
                        }
                        out.write(&[rec]);
                    }
                } else {
                    if let Some(b) = delims.byte(delim_index) {
                        if saved_len < saved.len() {
                            saved[saved_len] = b;
                            saved_len += 1;
                        }
                    }
                    delim_index += 1;
                }
            } else {
                somedone = true;
                if k + 1 != slot_n {
                    delims.emit(out, delim_index);
                    delim_index += 1;
                } else {
                    out.write(&[rec]);
                }
            }
            k += 1;
        }
    }

    let mut k = 0usize;
    while k < slot_n {
        if slots[k] == 1 {
            fs::close(fds[k]);
        }
        k += 1;
    }
    status
}
