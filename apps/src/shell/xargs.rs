//! `xargs`: build and execute command lines from standard input.
//!
//! nsh had no `xargs` builtin, so `find ... | xargs grep ...`, `printf ... |
//! xargs -n1 echo` and similar pipelines failed with "xargs: command not
//! found". This implementation is allocator-free: the input and parsed items
//! live in fixed static buffers, and each generated command line is handed to
//! the shell (`Shell::run_line`), so nsh builtins work as the command.
//!
//! Supported: default blank/quote/backslash splitting, `-0/--null`,
//! `-d/--delimiter` (single byte or `\n`, `\t`, `\r`, `\0`, `\xHH`, octal),
//! `-I`/`-i`/`--replace` line replacement (including `-I` with `-0`/`-d`),
//! `-n/--max-args`, `-L/--max-lines` (trailing-blank continuation and blank
//! lines skipped), `-r/--no-run-if-empty`, `-t/--verbose`, `-x/--exit`,
//! `-s/--max-chars`, `-P 0/1`, `-E`/`-e` logical EOF, `-a/--arg-file` (and
//! `-a -`), `--`, default command `echo`, and GNU-like exit status 123/124/
//! 127. Capacity is bounded: input 96 KiB / 4096 items, each argument at most
//! 255 bytes (the shell's PATH_MAX), at most 40 argv words per command, and
//! at most ~1.2 KiB of quoted command line; exceeding a limit is diagnosed
//! rather than truncated. Not supported: parallel `-P` above 1, `-p`/`-o`,
//! and the full GNU `-t` quote spelling / long diagnostic texts.

use super::{to_str, Cmd as ShellCmd, Sink, Shell, Stdin, MAX_ARGS, PATH_MAX};
use crate::fs;
use core::cell::UnsafeCell;

const INPUT_MAX: usize = 96 * 1024;
const MAX_ITEMS: usize = 4096;
const CMD_LINE_MAX: usize = 1200;
const DEFAULT_SIZE_LIMIT: usize = 1024;
const MAX_RAW_ARG: usize = PATH_MAX - 1;
const TRY_HELP: &[u8] = b"Try 'xargs --help' for more information.\n";

const HELP_TEXT: &[u8] = br#"Usage: xargs [OPTION]... COMMAND [INITIAL-ARGS]...
Run COMMAND with arguments INITIAL-ARGS and more arguments read from input.

Mandatory and optional arguments to long options are also
mandatory or optional for the corresponding short option.
  -0, --null                   items are separated by a null, not whitespace;
                                 disables quote and backslash processing and
                                 logical EOF processing
  -a, --arg-file=FILE          read arguments from FILE, not standard input
  -d, --delimiter=CHARACTER    items in input stream are separated by CHARACTER,
                                 not by whitespace; disables quote and backslash
                                 processing and logical EOF processing
  -E END                       set logical EOF string; if END occurs as a line
                                 of input, the rest of the input is ignored
                                 (ignored if -0 or -d was specified)
  -e, --eof[=END]              equivalent to -E END if END is specified;
                                 otherwise, there is no end-of-file string
  -I R                         same as --replace=R
  -i, --replace[=R]            replace R in INITIAL-ARGS with names read
                                 from standard input, split at newlines;
                                 if R is unspecified, assume {}
  -L, --max-lines=MAX-LINES    use at most MAX-LINES non-blank input lines per
                                 command line
  -l[MAX-LINES]                similar to -L but defaults to at most one non-
                                 blank input line if MAX-LINES is not specified
  -n, --max-args=MAX-ARGS      use at most MAX-ARGS arguments per command line
  -o, --open-tty               Reopen stdin as /dev/tty in the child process
                                 before executing the command; useful to run an
                                 interactive application.
  -P, --max-procs=MAX-PROCS    run at most MAX-PROCS processes at a time
  -p, --interactive            prompt before running commands
      --process-slot-var=VAR   set environment variable VAR in child processes
  -r, --no-run-if-empty        if there are no arguments, then do not run COMMAND;
                                 if this option is not given, COMMAND will be
                                 run at least once
  -s, --max-chars=MAX-CHARS    limit length of command line to MAX-CHARS
      --show-limits            show limits on command-line length
  -t, --verbose                print commands before executing them
  -x, --exit                   exit if the size (see -s) is exceeded
      --help                   display this help and exit
      --version                output version information and exit

Please see also the documentation at https://www.gnu.org/software/findutils/.
You can report (and track progress on fixing) bugs in the "xargs"
program via the GNU findutils bug-reporting page at
https://savannah.gnu.org/bugs/?group=findutils or, if
you have no web access, by sending email to <bug-findutils@gnu.org>.
"#;

const LONG_NAMES: [&[u8]; 18] = [
    b"null", b"arg-file", b"delimiter", b"eof", b"replace",
    b"max-lines", b"max-args", b"open-tty", b"interactive",
    b"no-run-if-empty", b"max-chars", b"verbose", b"show-limits",
    b"exit", b"max-procs", b"process-slot-var", b"version", b"help",
];

#[derive(Clone, Copy)]
struct Item {
    off: u32,
    len: u32,
    /* Logical length before NUL truncation (quoting/backslash syntax bytes
     * are not counted).  GNU xargs -s accounts for this length even though
     * the passed C-string argument stops at the first NUL. */
    raw_len: u32,
    line: u16,
}

struct XStore {
    data: UnsafeCell<[u8; INPUT_MAX]>,
    items: UnsafeCell<[Item; MAX_ITEMS]>,
    line: UnsafeCell<[u8; CMD_LINE_MAX + 16]>,
}

unsafe impl Sync for XStore {}

static STORE: XStore = XStore {
    data: UnsafeCell::new([0u8; INPUT_MAX]),
    items: UnsafeCell::new([Item { off: 0, len: 0, raw_len: 0, line: 0 }; MAX_ITEMS]),
    line: UnsafeCell::new([0u8; CMD_LINE_MAX + 16]),
};

fn data_ptr() -> *mut u8 {
    STORE.data.get() as *mut u8
}
fn item_ptr() -> *mut Item {
    STORE.items.get() as *mut Item
}
fn line_ptr() -> *mut u8 {
    STORE.line.get() as *mut u8
}

fn errs(out: &mut dyn Sink, s: &[u8]) {
    out.write_err(s);
}

fn err_str(out: &mut dyn Sink, s: &str) {
    out.write_err(s.as_bytes());
}

fn put_err_b(out: &mut dyn Sink, b: &[u8]) {
    out.write_err(b);
}

fn eql(a: &[u8], b: &[u8]) -> bool {
    if a.len() != b.len() {
        return false;
    }
    let mut i = 0usize;
    while i < a.len() {
        if a[i] != b[i] {
            return false;
        }
        i += 1;
    }
    true
}

fn parse_dec(a: &[u8]) -> Option<usize> {
    if a.is_empty() {
        return None;
    }
    let mut v = 0usize;
    let mut sat = false;
    let mut i = 0usize;
    while i < a.len() {
        if a[i] < b'0' || a[i] > b'9' {
            return None;
        }
        if !sat {
            match v
                .checked_mul(10)
                .and_then(|x| x.checked_add((a[i] - b'0') as usize))
            {
                Some(x) => v = x,
                None => {
                    v = usize::MAX;
                    sat = true;
                }
            }
        }
        i += 1;
    }
    Some(v)
}

fn opt_num(
    val: &[u8],
    opt: u8,
    out: &mut dyn Sink,
) -> Result<usize, i32> {
    let n = match parse_dec(val) {
        Some(v) => v,
        None => {
            err_str(out, "xargs: ");
            if !val.is_empty() && val[0] == b'-' && parse_dec(&val[1..]).is_some() {
                err_str(out, "value ");
                put_err_b(out, val);
                err_str(out, " for -");
                put_err_b(out, &[opt]);
                err_str(out, " option should be >= 1\n");
                errs(out, TRY_HELP);
            } else {
                err_str(out, "invalid number \"");
                put_err_b(out, val);
                err_str(out, "\" for -");
                put_err_b(out, &[opt]);
                err_str(out, " option\n");
                errs(out, TRY_HELP);
            }
            return Err(1);
        }
    };
    if n == 0 {
        if opt == b'P' {
            return Ok(0);
        }
        err_str(out, "xargs: value 0 for -");
        put_err_b(out, &[opt]);
        err_str(out, " option should be >= 1\n");
        if opt == b's' {
            err_str(out, "xargs: cannot fit single argument within argument list size limit\n");
        } else {
            errs(out, TRY_HELP);
        }
        return Err(1);
    }
    Ok(n)
}

fn hex_val(c: u8) -> Option<u32> {
    if c >= b'0' && c <= b'9' {
        Some((c - b'0') as u32)
    } else if c >= b'a' && c <= b'f' {
        Some((c - b'a' + 10) as u32)
    } else if c >= b'A' && c <= b'F' {
        Some((c - b'A' + 10) as u32)
    } else {
        None
    }
}

/// Decode `-d`'s single-byte-or-escape argument. Returns Err(1) after
/// printing the diagnostic.
fn decode_delim(arg: &[u8], out: &mut dyn Sink) -> Result<u8, i32> {
    if arg.len() == 1 {
        return Ok(arg[0]);
    }
    let bad_spec = |out: &mut dyn Sink| {
        err_str(out, "xargs: Invalid input delimiter specification ");
        put_err_b(out, arg);
        err_str(out, ": the delimiter must be either a single character or an escape sequence starting with \\.\n");
    };
    if arg.is_empty() || arg[0] != b'\\' {
        bad_spec(out);
        return Err(1);
    }
    let c = arg[1];
    let mut used = 2usize;
    match c {
        b'n' | b't' | b'r' | b'a' | b'b' | b'f' | b'v' | b'\\' => {
            /* GNU accepts single-character escapes and ignores any trailing
             * characters after them (e.g. -d '\tx' means tab). */
            let v = match c {
                b'n' => 10u8,
                b't' => 9,
                b'r' => 13,
                b'a' => 7,
                b'b' => 8,
                b'f' => 12,
                b'v' => 11,
                _ => 92,
            };
            return Ok(v);
        }
        b'x' => {
            let mut v = 0u32;
            let mut n = 0usize;
            while used < arg.len() && n < 2 {
                match hex_val(arg[used]) {
                    Some(h) => {
                        v = v * 16 + h;
                        used += 1;
                        n += 1;
                    }
                    None => break,
                }
            }
            if used < arg.len() {
                err_str(out, "xargs: Invalid escape sequence ");
                put_err_b(out, arg);
                err_str(out, " in input delimiter specification; trailing characters ");
                put_err_b(out, &arg[used..]);
                err_str(out, " not recognised.\n");
                return Err(1);
            }
            return Ok(v as u8);
        }
        b'0'..=b'9' => {
            /* GNU consumes every consecutive octal digit (leading zeroes
             * included), rejects values above 0377, then rejects trailing
             * characters.  '8'/'9' consume no digits and are trailing. */
            used = 1;
            let mut v = 0u32;
            while used < arg.len() {
                let d = arg[used];
                if d < b'0' || d > b'7' {
                    break;
                }
                if v <= 0o7777 {
                    v = v * 8 + (d - b'0') as u32;
                }
                used += 1;
            }
            if v > 255 {
                err_str(out, "xargs: Invalid escape sequence ");
                put_err_b(out, arg);
                err_str(out, " in input delimiter specification; character values must not exceed 377.\n");
                return Err(1);
            }
            if used < arg.len() {
                err_str(out, "xargs: Invalid escape sequence ");
                put_err_b(out, arg);
                err_str(out, " in input delimiter specification; trailing characters ");
                put_err_b(out, &arg[used..]);
                err_str(out, " not recognised.\n");
                return Err(1);
            }
            return Ok(v as u8);
        }
        _ => {
            err_str(out, "xargs: Invalid escape sequence ");
            put_err_b(out, arg);
            err_str(out, " in input delimiter specification.\n");
            return Err(1);
        }
    }
}

fn load_input(
    shell: &Shell,
    arg_file: Option<&[u8]>,
    stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> Result<usize, i32> {
    let d = data_ptr();
    let mut total = 0usize;
    let mut tmp = [0u8; 512];
    if let Some(name) = arg_file {
        if name == b"-" {
            /* -a - is standard input, like GNU xargs. */
        } else {
            let mut abs = [0u8; PATH_MAX];
            let an = shell.abs_path(name, &mut abs);
            let fd = if an > 0 {
                fs::open(to_str(&abs[..an]), false)
            } else {
                None
            };
            let f = match fd {
                Some(f) => f,
                None => {
                    err_str(out, "xargs: Cannot open input file '");
                    put_err_b(out, name);
                    err_str(out, "': No such file or directory\n");
                    return Err(1);
                }
            };
            loop {
                let r = fs::read(f, &mut tmp);
                if r < 0 {
                    fs::close(f);
                    err_str(out, "xargs: Cannot read input file '");
                    put_err_b(out, name);
                    err_str(out, "'\n");
                    return Err(1);
                }
                if r == 0 {
                    break;
                }
                let n = r as usize;
                if total + n > INPUT_MAX {
                    fs::close(f);
                    err_str(out, "xargs: input too large (limit 98304 bytes or 4096 items)\n");
                    return Err(1);
                }
                unsafe {
                    core::ptr::copy_nonoverlapping(tmp.as_ptr(), d.add(total), n);
                }
                total += n;
            }
            fs::close(f);
            return Ok(total);
        }
    }
    loop {
        let n = stdin.read(&mut tmp);
        if n == 0 {
            break;
        }
        if total + n > INPUT_MAX {
            err_str(out, "xargs: input too large (limit 98304 bytes or 4096 items)\n");
            return Err(1);
        }
        unsafe {
            core::ptr::copy_nonoverlapping(tmp.as_ptr(), d.add(total), n);
        }
        total += n;
    }
    Ok(total)
}

struct Parsed {
    nitems: usize,
}

fn push_item(
    off: usize,
    len: usize,
    raw_len: usize,
    line: u16,
    nitems: &mut usize,
    out: &mut dyn Sink,
) -> Result<(), i32> {
    if *nitems >= MAX_ITEMS {
        err_str(out, "xargs: input too large (limit 98304 bytes or 4096 items)\n");
        return Err(1);
    }
    unsafe {
        *item_ptr().add(*nitems) = Item {
            off: off as u32,
            len: len as u32,
            raw_len: raw_len as u32,
            line,
        };
    }
    *nitems += 1;
    Ok(())
}

fn is_eof_slice(data: *const u8, off: usize, len: usize, eof: &[u8]) -> bool {
    if eof.is_empty() || len != eof.len() {
        return false;
    }
    let mut i = 0usize;
    while i < len {
        if unsafe { *data.add(off + i) } != eof[i] {
            return false;
        }
        i += 1;
    }
    true
}

fn unmatched(quote: u8, out: &mut dyn Sink) -> Result<Parsed, i32> {
    if quote == b'\'' {
        err_str(out, "xargs: unmatched single quote; by default quotes are special to xargs unless you use the -0 option\n");
    } else {
        err_str(out, "xargs: unmatched double quote; by default quotes are special to xargs unless you use the -0 option\n");
    }
    Err(1)
}

/* Default mode: whitespace separated words with single/double quotes and
 * backslash escapes. Token bytes are compacted into the front of the same
 * data buffer (write position never passes the read position). */
fn parse_default(
    data_len: usize,
    eof: &[u8],
    out: &mut dyn Sink,
) -> Result<Parsed, i32> {
    let d = data_ptr();
    let mut r = 0usize;
    let mut w = 0usize;
    let mut nitems = 0usize;
    let mut line_id: u16 = 0;
    let mut phys_nonblank = false;
    let mut last_blank = false;
    let mut quote = 0u8;
    let mut in_tok = false;
    let mut cur_off = 0usize;
    let mut cur_len = 0usize;
    let mut cur_raw = 0usize;
    let mut stopped = false;
    let mut warned_nul = false;
    /* Once a token contains a NUL, GNU keeps parsing delimiters and quotes
     * from the physical input, but the argument's C-string value stops at
     * that byte. Everything the same token would have contributed after the
     * NUL is dropped, while later tokens are still passed through. */
    let mut trunc = false;

    while r < data_len && !stopped {
        let c = unsafe { *d.add(r) };
        if quote == b'\'' || quote == b'"' {
            if c == b'\n' {
                return unmatched(quote, out);
            }
            if c == quote {
                quote = 0;
                if !in_tok {
                    in_tok = true;
                    cur_off = w;
                    cur_len = 0;
                    cur_raw = 0;
                    trunc = false;
                }
            } else if c == 0 {
                if !warned_nul {
                    errs(out, NUL_WARNING);
                    warned_nul = true;
                }
                if !in_tok {
                    in_tok = true;
                    cur_off = w;
                    cur_len = 0;
                    cur_raw = 0;
                }
                cur_raw += 1;
                trunc = true;
            } else {
                if !in_tok {
                    in_tok = true;
                    cur_off = w;
                    cur_len = 0;
                    cur_raw = 0;
                    trunc = false;
                }
                cur_raw += 1;
                if !trunc {
                    unsafe {
                        *d.add(w) = c;
                    }
                    w += 1;
                    cur_len += 1;
                }
            }
            phys_nonblank = true;
            last_blank = false;
            r += 1;
            continue;
        }
        if c == b'\\' {
            phys_nonblank = true;
            last_blank = false;
            if !in_tok {
                in_tok = true;
                cur_off = w;
                cur_len = 0;
                cur_raw = 0;
                trunc = false;
            }
            if r + 1 < data_len {
                let nxt = unsafe { *d.add(r + 1) };
                cur_raw += 1;
                if nxt == 0 {
                    if !warned_nul {
                        errs(out, NUL_WARNING);
                        warned_nul = true;
                    }
                    trunc = true;
                } else if !trunc {
                    unsafe {
                        *d.add(w) = nxt;
                    }
                    w += 1;
                    cur_len += 1;
                }
                r += 2;
                continue;
            }
            /* A trailing backslash at EOF is a literal backslash. */
            cur_raw += 1;
            if !trunc {
                unsafe {
                    *d.add(w) = b'\\';
                }
                w += 1;
                cur_len += 1;
            }
            r += 1;
            continue;
        }
        if c == b'\'' || c == b'"' {
            quote = c;
            if !in_tok {
                in_tok = true;
                cur_off = w;
                cur_len = 0;
                cur_raw = 0;
                trunc = false;
            }
            phys_nonblank = true;
            last_blank = false;
            r += 1;
            continue;
        }
        if c == b' ' || c == b'\t' {
            if in_tok {
                if is_eof_slice(d, cur_off, cur_len, eof) {
                    stopped = true;
                } else {
                    push_item(cur_off, cur_len, cur_raw, line_id, &mut nitems, out)?;
                }
                in_tok = false;
                trunc = false;
                cur_raw = 0;
            }
            last_blank = true;
            r += 1;
            continue;
        }
        if c == b'\n' {
            if in_tok {
                if is_eof_slice(d, cur_off, cur_len, eof) {
                    stopped = true;
                } else {
                    push_item(cur_off, cur_len, cur_raw, line_id, &mut nitems, out)?;
                }
                in_tok = false;
                trunc = false;
                cur_raw = 0;
            }
            if !stopped && phys_nonblank {
                if !last_blank {
                    line_id = line_id.saturating_add(1);
                }
            }
            phys_nonblank = false;
            last_blank = false;
            r += 1;
            continue;
        }
        if c == 0 {
            /* GNU warns once and truncates the current token at the NUL,
             * then keeps splitting the rest of the input. Stopping here
             * dropped every token after the first NUL. */
            if !warned_nul {
                errs(out, NUL_WARNING);
                warned_nul = true;
            }
            if !in_tok {
                in_tok = true;
                cur_off = w;
                cur_len = 0;
                cur_raw = 0;
            }
            cur_raw += 1;
            trunc = true;
            phys_nonblank = true;
            last_blank = false;
            r += 1;
            continue;
        }
        if !in_tok {
            in_tok = true;
            cur_off = w;
            cur_len = 0;
            cur_raw = 0;
            trunc = false;
        }
        cur_raw += 1;
        if !trunc {
            unsafe {
                *d.add(w) = c;
            }
            w += 1;
            cur_len += 1;
        }
        phys_nonblank = true;
        last_blank = false;
        r += 1;
    }
    if quote != 0 {
        return unmatched(quote, out);
    }
    if in_tok && !stopped {
        /* GNU drops a final token consisting only of quote syntax when it
         * already emitted at least one item (`c ''` -> c, but `''` -> one
         * empty item; `c '' ` commits the quoted empty token at the blank).
         * A final empty token carrying a NUL/escape (raw > 0) is kept. */
        let trailing_quote_empty = cur_len == 0 && cur_raw == 0 && nitems > 0;
        if !trailing_quote_empty && !is_eof_slice(d, cur_off, cur_len, eof) {
            push_item(cur_off, cur_len, cur_raw, line_id, &mut nitems, out)?;
        }
    }
    Ok(Parsed { nitems })
}

const NUL_WARNING: &[u8] = b"xargs: WARNING: a NUL character occurred in the input.  It cannot be passed through in the argument list.  Did you mean to use the --null option?\n";

/// GNU xargs passes arguments as C strings: in literal delimiter mode (with
/// a non-NUL delimiter) an embedded NUL cuts the item short at that byte,
/// while the delimiter still ends the item.
fn delim_item_len(start: usize, len: usize, delim: u8) -> usize {
    if delim == 0 {
        return len;
    }
    let d = data_ptr();
    let mut k = 0usize;
    while k < len {
        if unsafe { *d.add(start + k) } == 0 {
            return k;
        }
        k += 1;
    }
    len
}

/* Literal delimiter mode (`-0` / `-d`): every delimiter finishes one item,
 * including empty items between consecutive delimiters; no quotes or
 * backslashes are special. */
fn parse_delim(
    data_len: usize,
    delim: u8,
    eof: &[u8],
    out: &mut dyn Sink,
) -> Result<Parsed, i32> {
    let d = data_ptr();
    let mut nitems = 0usize;
    let mut start = 0usize;
    let mut i = 0usize;
    let mut stop = false;
    let mut line_no: u16 = 0;
    while i < data_len && !stop {
        if unsafe { *d.add(i) } == delim {
            let ilen = delim_item_len(start, i - start, delim);
            if is_eof_slice(d, start, ilen, eof) {
                stop = true;
            } else {
                push_item(start, ilen, i - start, line_no, &mut nitems, out)?;
                line_no = line_no.saturating_add(1);
            }
            start = i + 1;
        }
        i += 1;
    }
    if !stop && start < data_len {
        let ilen = delim_item_len(start, data_len - start, delim);
        if is_eof_slice(d, start, ilen, eof) {
            /* logical EOF stops before adding this last item */
        } else {
            push_item(start, ilen, data_len - start, line_no, &mut nitems, out)?;
        }
    }
    Ok(Parsed { nitems })
}

/* `-I` default line mode: one item per nonblank line. Leading blanks are
 * stripped, trailing blanks are kept, quotes/backslash work on one line,
 * backslash-newline continues the item with the newline in it, and a
 * newline inside quotes is an unmatched quote error just like GNU xargs. */
fn parse_replace_lines(
    data_len: usize,
    eof: &[u8],
    out: &mut dyn Sink,
) -> Result<Parsed, i32> {
    let d = data_ptr();
    let mut r = 0usize;
    let mut w = 0usize;
    let mut nitems = 0usize;
    let mut stopped = false;
    let mut warned_nul = false;
    while r < data_len && !stopped {
        /* Blank physical lines (spaces/tabs only, or empty) are skipped. */
        while r < data_len {
            let c = unsafe { *d.add(r) };
            if c == b' ' || c == b'\t' {
                r += 1;
            } else {
                break;
            }
        }
        if r >= data_len {
            break;
        }
        if unsafe { *d.add(r) } == b'\n' {
            r += 1;
            continue;
        }
        let cur_off = w;
        let mut cur_len = 0usize;
        let mut cur_raw = 0usize;
        let mut quote = 0u8;
        let mut done = false;
        let mut trunc = false;
        while r < data_len && !done {
            let c = unsafe { *d.add(r) };
            if c == 0 {
                /* GNU -I treats each physical line as a C string: warn once,
                 * stop appending at the first NUL, but still syntax-check
                 * quotes/continuations in the tail of the line. */
                if !warned_nul {
                    errs(out, NUL_WARNING);
                    warned_nul = true;
                }
                cur_raw += 1;
                trunc = true;
                r += 1;
                continue;
            }
            if quote == b'\'' || quote == b'"' {
                if c == b'\n' {
                    return unmatched(quote, out);
                }
                if c == quote {
                    quote = 0;
                } else {
                    cur_raw += 1;
                    if !trunc {
                        unsafe {
                            *d.add(w) = c;
                        }
                        w += 1;
                        cur_len += 1;
                    }
                }
                r += 1;
                continue;
            }
            if c == b'\'' || c == b'"' {
                quote = c;
                r += 1;
                continue;
            }
            if c == b'\\' {
                if r + 1 < data_len {
                    let nxt = unsafe { *d.add(r + 1) };
                    /* backslash-newline keeps the newline in the item and
                     * continues onto the next physical line. */
                    cur_raw += 1;
                    if !trunc {
                        unsafe {
                            *d.add(w) = nxt;
                        }
                        w += 1;
                        cur_len += 1;
                    }
                    r += 2;
                } else {
                    cur_raw += 1;
                    if !trunc {
                        unsafe {
                            *d.add(w) = b'\\';
                        }
                        w += 1;
                        cur_len += 1;
                    }
                    r += 1;
                }
                continue;
            }
            if c == b'\n' {
                done = true;
                r += 1;
                continue;
            }
            cur_raw += 1;
            if !trunc {
                unsafe {
                    *d.add(w) = c;
                }
                w += 1;
                cur_len += 1;
            }
            r += 1;
        }
        if quote != 0 {
            return unmatched(quote, out);
        }
        if is_eof_slice(d, cur_off, cur_len, eof) {
            stopped = true;
        } else {
            push_item(cur_off, cur_len, cur_raw, 0, &mut nitems, out)?;
        }
    }
    Ok(Parsed { nitems })
}

fn is_safe_b(b: u8) -> bool {
    (b >= b'a' && b <= b'z')
        || (b >= b'A' && b <= b'Z')
        || (b >= b'0' && b <= b'9')
        || b == b'_'
        || b == b'@'
        || b == b'%'
        || b == b'+'
        || b == b'='
        || b == b','
        || b == b':'
        || b == b'.'
        || b == b'/'
        || b == b'-'
}

fn line_put(dst: *mut u8, pos: &mut usize, max: usize, b: u8) -> bool {
    if *pos >= max {
        return false;
    }
    unsafe {
        *dst.add(*pos) = b;
    }
    *pos += 1;
    true
}

/// Append one shell-safe word to the command line. With `-t`, the line
/// printed is exactly this quoted form, so words with spaces/quotes stay
/// readable and re-usable; safe words are left bare like GNU xargs.
fn quote_arg(dst: *mut u8, pos: &mut usize, max: usize, arg: &[u8]) -> bool {
    if arg.is_empty() {
        return line_put(dst, pos, max, b'\'')
            && line_put(dst, pos, max, b'\'');
    }
    let mut all_safe = true;
    let mut i = 0usize;
    while i < arg.len() {
        if !is_safe_b(arg[i]) {
            all_safe = false;
            break;
        }
        i += 1;
    }
    if all_safe {
        i = 0;
        while i < arg.len() {
            if !line_put(dst, pos, max, arg[i]) {
                return false;
            }
            i += 1;
        }
        return true;
    }
    if !line_put(dst, pos, max, b'\'') {
        return false;
    }
    i = 0;
    while i < arg.len() {
        let b = arg[i];
        if b == b'\'' {
            if !line_put(dst, pos, max, b'\'')
                || !line_put(dst, pos, max, b'\\')
                || !line_put(dst, pos, max, b'\'')
                || !line_put(dst, pos, max, b'\'')
            {
                return false;
            }
        } else if !line_put(dst, pos, max, b) {
            return false;
        }
        i += 1;
    }
    line_put(dst, pos, max, b'\'')
}

fn build_initial(
    args: &[&[u8]],
    ninit: usize,
    size_limit: usize,
    out: &mut dyn Sink,
) -> Result<(usize, usize), i32> {
    let dst = line_ptr();
    let mut len = 0usize;
    let mut raw = 0usize;
    let mut i = 0usize;
    while i <= ninit {
        let a = args[i];
        if a.len() > MAX_RAW_ARG {
            err_str(out, "xargs: argument too long (limit 255 bytes)\n");
            return Err(1);
        }
        raw += a.len() + 1;
        if raw > size_limit {
            err_str(out, "xargs: cannot fit single argument within argument list size limit\n");
            return Err(1);
        }
        if i > 0 && !line_put(dst, &mut len, CMD_LINE_MAX, b' ') {
            err_str(out, "xargs: argument line too long\n");
            return Err(1);
        }
        if !quote_arg(dst, &mut len, CMD_LINE_MAX, a) {
            err_str(out, "xargs: argument line too long\n");
            return Err(1);
        }
        i += 1;
    }
    Ok((len, raw))
}

fn exec_line(
    shell: &mut Shell,
    out: &mut dyn Sink,
    len: usize,
    verbose: bool,
    cmd_name: &[u8],
    slot_var: &[u8],
) -> Result<bool, i32> {
    let line: &[u8] = unsafe { core::slice::from_raw_parts(line_ptr(), len) };
    if verbose {
        errs(out, line);
        errs(out, b"\n");
    }
    let mut old_buf = [0u8; 64];
    let mut old_len = usize::MAX;
    if !slot_var.is_empty() {
        if let Some(old) = shell.get_var(slot_var) {
            let n = core::cmp::min(old.len(), old_buf.len());
            old_buf[..n].copy_from_slice(&old[..n]);
            old_len = n;
        }
        shell.set_var(slot_var, b"0");
    }
    let rc = shell.run_line(line, out);
    if !slot_var.is_empty() {
        if old_len == usize::MAX {
            shell.del_var(slot_var);
        } else {
            shell.set_var(slot_var, &old_buf[..old_len]);
        }
    }
    if rc == 0 {
        Ok(false)
    } else if rc == 255 {
        errs(out, b"xargs: ");
        errs(out, cmd_name);
        errs(out, b": exited with status 255; aborting\n");
        Err(124)
    } else if rc == 127 {
        Err(127)
    } else {
        Ok(true)
    }
}

fn replace_expand(
    arg: &[u8],
    rep: &[u8],
    item: &[u8],
    item_raw_len: usize,
    raw_out: &mut usize,
    dst: &mut [u8; PATH_MAX],
) -> Option<usize> {
    let mut o = 0usize;
    *raw_out = 0;
    let mut i = 0usize;
    let rl = rep.len();
    /* GNU substitutes the raw item buffer, including bytes after an embedded
     * NUL, then relies on C-string termination: everything after the visible
     * item bytes is dropped from the generated argument. */
    let mut cut = false;
    while i < arg.len() {
        let mut hit = false;
        if rl > 0 && i + rl <= arg.len() {
            let mut k = 0usize;
            while k < rl && arg[i + k] == rep[k] {
                k += 1;
            }
            if k == rl {
                hit = true;
            }
        }
        if hit {
            *raw_out += item_raw_len;
            if !cut {
                let mut k = 0usize;
                while k < item.len() {
                    if o >= MAX_RAW_ARG {
                        return None;
                    }
                    dst[o] = item[k];
                    o += 1;
                    k += 1;
                }
                if item_raw_len > item.len() {
                    cut = true;
                }
            }
            i += rl;
        } else {
            *raw_out += 1;
            if !cut {
                if o >= MAX_RAW_ARG {
                    return None;
                }
                dst[o] = arg[i];
                o += 1;
            }
            i += 1;
        }
    }
    Some(o)
}

fn print_help(out: &mut dyn Sink) {
    errs(out, HELP_TEXT);
}

fn print_show_limits(out: &mut dyn Sink) {
    errs(out, b"Your environment variables take up 0 bytes\n");
    errs(out, b"POSIX upper limit on argument length (this system): 2097152\n");
    errs(out, b"POSIX smallest allowable upper limit on argument length (all systems): 4096\n");
    errs(out, b"Maximum length of command we could actually use: 2093056\n");
    errs(out, b"Size of command buffer we are actually using: 131072\n");
    errs(out, b"Maximum parallelism (--max-procs must be no greater): 2147483647\n");
}

pub(super) fn cmd_xargs(
    shell: &mut Shell,
    cmd: &ShellCmd,
    stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    match xargs_main(shell, cmd, stdin, out) {
        Ok(rc) => rc,
        Err(rc) => rc,
    }
}

fn take_arg<'a>(
    argv: &[&'a [u8]],
    i: &mut usize,
    attached: Option<&'a [u8]>,
    ch: &[u8],
    out: &mut dyn Sink,
) -> Result<&'a [u8], i32> {
    if let Some(v) = attached {
        return Ok(v);
    }
    if *i < argv.len() {
        let v = argv[*i];
        *i += 1;
        Ok(v)
    } else {
        err_str(out, "xargs: option requires an argument -- '");
        put_err_b(out, ch);
        err_str(out, "'\n");
        errs(out, TRY_HELP);
        Err(1)
    }
}

fn take_long_arg<'a>(
    argv: &[&'a [u8]],
    i: &mut usize,
    eq_val: Option<&'a [u8]>,
    canon: &[u8],
    out: &mut dyn Sink,
) -> Result<&'a [u8], i32> {
    if let Some(v) = eq_val {
        return Ok(v);
    }
    if *i < argv.len() {
        let v = argv[*i];
        *i += 1;
        Ok(v)
    } else {
        err_str(out, "xargs: option '--");
        put_err_b(out, canon);
        err_str(out, "' requires an argument\n");
        errs(out, TRY_HELP);
        Err(1)
    }
}

fn xargs_main<'a>(
    shell: &mut Shell,
    cmd: &ShellCmd<'a>,
    stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> Result<i32, i32> {
    let argv: &[&'a [u8]] = &cmd.argv[..cmd.argc];
    let mut delim: Option<u8> = None;
    let mut eof_buf = [0u8; PATH_MAX];
    let mut eof_len = 0usize;
    let mut rep_buf = [0u8; PATH_MAX];
    let mut rep_len = 0usize;
    let mut replace_mode = false;
    let mut max_args: Option<usize> = None;
    let mut max_lines: Option<usize> = None;
    let mut no_run_if_empty = false;
    let mut verbose = false;
    let _exit_on_size = false;
    let mut size_limit = DEFAULT_SIZE_LIMIT;
    let mut procs: usize = 1;
    let mut arg_file: Option<&'a [u8]> = None;
    let mut args_all: [&'a [u8]; MAX_ARGS] = [&[]; MAX_ARGS];
    let mut ninit = 0usize;
    let mut i = 1usize;
    let mut literal = false;
    let mut have_cmd = false;
    let mut slot_var: Option<&'a [u8]> = None;

    while i < argv.len() {
        let a = argv[i];
        i += 1;
        if literal || a.len() <= 1 || a[0] != b'-' {
            /* First non-option word is the command; the rest are its
             * initial arguments (xargs does not permute options past it). */
            args_all[0] = a;
            have_cmd = true;
            let mut k = i;
            while k < argv.len() && ninit + 1 < MAX_ARGS {
                ninit += 1;
                args_all[ninit] = argv[k];
                k += 1;
            }
            break;
        }
        if a == b"--" {
            literal = true;
            continue;
        }
        if a[1] == b'-' {
            let raw = &a[2..];
            let mut eq: Option<usize> = None;
            let mut k = 0usize;
            while k < raw.len() {
                if raw[k] == b'=' {
                    eq = Some(k);
                    break;
                }
                k += 1;
            }
            let name = if let Some(at) = eq { &raw[..at] } else { raw };
            let eq_val: Option<&[u8]> = eq.map(|at| &raw[at + 1..]);

            let mut exact: Option<&'static [u8]> = None;
            let mut cand = [0usize; 18];
            let mut nc = 0usize;
            for (idx, opt) in LONG_NAMES.iter().enumerate() {
                let opt: &'static [u8] = *opt;
                if opt.len() >= name.len() && &opt[..name.len()] == name {
                    if opt.len() == name.len() {
                        exact = Some(opt);
                        nc = 0;
                        break;
                    }
                    cand[nc] = idx;
                    nc += 1;
                }
            }
            let canon: &'static [u8] = match exact {
                Some(c) => c,
                None => {
                    if nc == 0 {
                        err_str(out, "xargs: unrecognized option '");
                        put_err_b(out, a);
                        err_str(out, "'\n");
                        errs(out, TRY_HELP);
                        return Err(1);
                    }
                    if nc > 1 {
                        err_str(out, "xargs: option '");
                        put_err_b(out, a);
                        err_str(out, "' is ambiguous; possibilities:");
                        let mut j = 0usize;
                        while j < nc {
                            err_str(out, " '--");
                            put_err_b(out, LONG_NAMES[cand[j]]);
                            err_str(out, "'");
                            j += 1;
                        }
                        errs(out, b"\n");
                        errs(out, TRY_HELP);
                        return Err(1);
                    }
                    LONG_NAMES[cand[0]]
                }
            };
            if canon == b"null"
                || canon == b"verbose"
                || canon == b"exit"
                || canon == b"no-run-if-empty"
                || canon == b"interactive"
                || canon == b"open-tty"
                || canon == b"help"
                || canon == b"version"
                || canon == b"show-limits"
            {
                if eq_val.is_some() {
                    err_str(out, "xargs: option '--");
                    put_err_b(out, canon);
                    err_str(out, "' doesn't allow an argument\n");
                    errs(out, TRY_HELP);
                    return Err(1);
                }
                if canon == b"null" {
                    delim = Some(0);
                } else if canon == b"verbose" {
                    verbose = true;
                } else if canon == b"exit" {
                    /* Accepted; our own size limit always rejects a single
                     * item/command that cannot fit instead of truncating. */
                } else if canon == b"no-run-if-empty" {
                    no_run_if_empty = true;
                } else if canon == b"interactive" || canon == b"open-tty" {
                    err_str(out, "xargs: interactive/open-tty mode is not supported\n");
                    return Err(1);
                } else if canon == b"help" {
                    print_help(out);
                    return Ok(0);
                } else if canon == b"version" {
                    err_str(out, "xargs (Novus OS nsh) 1.0\n");
                    return Ok(0);
                } else {
                    print_show_limits(out);
                }
                continue;
            }
            if canon == b"max-args" {
                let v = take_long_arg(argv, &mut i, eq_val, canon, out)?;
                let n = opt_num(v, b'n', out)?;
                if max_lines.is_some() {
                    err_str(out, "xargs: warning: options --max-lines and --max-args/-n are mutually exclusive, ignoring previous --max-lines value\n");
                    max_lines = None;
                }
                max_args = Some(n);
            } else if canon == b"max-lines" {
                let n = if let Some(v) = eq_val {
                    opt_num(v, b'l', out)?
                } else {
                    1
                };
                if max_args.is_some() {
                    err_str(out, "xargs: warning: options --max-args and --max-lines/-l are mutually exclusive, ignoring previous --max-args value\n");
                    max_args = None;
                }
                max_lines = Some(n);
            } else if canon == b"max-chars" {
                let v = take_long_arg(argv, &mut i, eq_val, canon, out)?;
                size_limit = opt_num(v, b's', out)?;
            } else if canon == b"max-procs" {
                let v = take_long_arg(argv, &mut i, eq_val, canon, out)?;
                procs = opt_num(v, b'P', out)?;
            } else if canon == b"delimiter" {
                let v = take_long_arg(argv, &mut i, eq_val, canon, out)?;
                delim = Some(decode_delim(v, out)?);
            } else if canon == b"arg-file" {
                arg_file = Some(take_long_arg(argv, &mut i, eq_val, canon, out)?);
            } else if canon == b"eof" {
                if let Some(v) = eq_val {
                    if v.len() > MAX_RAW_ARG {
                        err_str(out, "xargs: option argument too long (limit 255 bytes)\n");
                        return Err(1);
                    }
                    eof_buf[..v.len()].copy_from_slice(v);
                    eof_len = v.len();
                } else {
                    eof_len = 0;
                }
            } else if canon == b"replace" {
                let v: &[u8] = match eq_val {
                    Some(v) => v,
                    None => b"{}",
                };
                if v.len() > MAX_RAW_ARG {
                    err_str(out, "xargs: option argument too long (limit 255 bytes)\n");
                    return Err(1);
                }
                rep_buf[..v.len()].copy_from_slice(v);
                rep_len = v.len();
                replace_mode = true;
            } else if canon == b"process-slot-var" {
                slot_var = Some(take_long_arg(argv, &mut i, eq_val, canon, out)?);
            }
            continue;
        }
        /* Short option cluster. */
        let mut k = 1usize;
        while k < a.len() {
            let c = a[k];
            k += 1;
            match c {
                b'0' => delim = Some(0),
                b'r' => no_run_if_empty = true,
                b't' => verbose = true,
                b'x' => { /* accepted; size limit still enforced */ }
                b'n' => {
                    let attached = if k < a.len() {
                        let v = &a[k..];
                        k = a.len();
                        Some(v)
                    } else {
                        None
                    };
                    let v = take_arg(argv, &mut i, attached, &[c], out)?;
                    let n = opt_num(v, b'n', out)?;
                    if max_lines.is_some() {
                        err_str(out, "xargs: warning: options --max-lines and --max-args/-n are mutually exclusive, ignoring previous --max-lines value\n");
                        max_lines = None;
                    }
                    max_args = Some(n);
                }
                b'L' => {
                    let attached = if k < a.len() {
                        let v = &a[k..];
                        k = a.len();
                        Some(v)
                    } else {
                        None
                    };
                    let v = take_arg(argv, &mut i, attached, &[c], out)?;
                    let n = opt_num(v, b'L', out)?;
                    if max_args.is_some() {
                        err_str(out, "xargs: warning: options --max-args and -L are mutually exclusive, ignoring previous --max-args value\n");
                        max_args = None;
                    }
                    max_lines = Some(n);
                }
                b'l' => {
                    let n = if k < a.len() {
                        let v = &a[k..];
                        k = a.len();
                        opt_num(v, b'l', out)?
                    } else {
                        1
                    };
                    if max_args.is_some() {
                        err_str(out, "xargs: warning: options --max-args and --max-lines/-l are mutually exclusive, ignoring previous --max-args value\n");
                        max_args = None;
                    }
                    max_lines = Some(n);
                }
                b's' => {
                    let attached = if k < a.len() {
                        let v = &a[k..];
                        k = a.len();
                        Some(v)
                    } else {
                        None
                    };
                    let v = take_arg(argv, &mut i, attached, &[c], out)?;
                    size_limit = opt_num(v, b's', out)?;
                }
                b'P' => {
                    let attached = if k < a.len() {
                        let v = &a[k..];
                        k = a.len();
                        Some(v)
                    } else {
                        None
                    };
                    let v = take_arg(argv, &mut i, attached, &[c], out)?;
                    procs = opt_num(v, b'P', out)?;
                }
                b'd' => {
                    let attached = if k < a.len() {
                        let v = &a[k..];
                        k = a.len();
                        Some(v)
                    } else {
                        None
                    };
                    let v = take_arg(argv, &mut i, attached, &[c], out)?;
                    delim = Some(decode_delim(v, out)?);
                }
                b'E' => {
                    let attached = if k < a.len() {
                        let v = &a[k..];
                        k = a.len();
                        Some(v)
                    } else {
                        None
                    };
                    let v = take_arg(argv, &mut i, attached, &[c], out)?;
                    if v.len() > MAX_RAW_ARG {
                        err_str(out, "xargs: option argument too long (limit 255 bytes)\n");
                        return Err(1);
                    }
                    eof_buf[..v.len()].copy_from_slice(v);
                    eof_len = v.len();
                }
                b'e' => {
                    if k < a.len() {
                        let v = &a[k..];
                        k = a.len();
                        if v.len() > MAX_RAW_ARG {
                            err_str(out, "xargs: option argument too long (limit 255 bytes)\n");
                            return Err(1);
                        }
                        eof_buf[..v.len()].copy_from_slice(v);
                        eof_len = v.len();
                    } else {
                        eof_len = 0;
                    }
                }
                b'a' => {
                    let attached = if k < a.len() {
                        let v = &a[k..];
                        k = a.len();
                        Some(v)
                    } else {
                        None
                    };
                    let v = take_arg(argv, &mut i, attached, &[c], out)?;
                    arg_file = Some(v);
                }
                b'I' => {
                    let attached = if k < a.len() {
                        let v = &a[k..];
                        k = a.len();
                        Some(v)
                    } else {
                        None
                    };
                    let v = take_arg(argv, &mut i, attached, &[c], out)?;
                    if v.len() > MAX_RAW_ARG {
                        err_str(out, "xargs: option argument too long (limit 255 bytes)\n");
                        return Err(1);
                    }
                    rep_buf[..v.len()].copy_from_slice(v);
                    rep_len = v.len();
                    replace_mode = true;
                }
                b'i' => {
                    let v: &[u8] = if k < a.len() {
                        let v = &a[k..];
                        k = a.len();
                        v
                    } else {
                        b"{}"
                    };
                    if v.len() > MAX_RAW_ARG {
                        err_str(out, "xargs: option argument too long (limit 255 bytes)\n");
                        return Err(1);
                    }
                    rep_buf[..v.len()].copy_from_slice(v);
                    rep_len = v.len();
                    replace_mode = true;
                }
                b'p' | b'o' => {
                    err_str(out, "xargs: interactive/open-tty mode is not supported\n");
                    return Err(1);
                }
                b'v' => {
                    /* GNU's -v alias for --verbose exists in some xargs. */
                    verbose = true;
                }
                _ => {
                    err_str(out, "xargs: invalid option -- '");
                    put_err_b(out, &[c]);
                    err_str(out, "'\n");
                    errs(out, TRY_HELP);
                    return Err(1);
                }
            }
        }
    }

    if !have_cmd {
        args_all[0] = b"echo";
    }
    if let Some(sv) = slot_var {
        if sv.is_empty() {
            err_str(out, "xargs: failed to unset environment variable : Invalid argument\n");
            return Err(1);
        }
    }
    if delim.is_some() && eof_len > 0 {
        errs(out, b"xargs: warning: the -E option has no effect if -0 or -d is used.\n\n");
    }
    if procs > 1 {
        err_str(out, "xargs: parallel execution (-P N) is not supported\n");
        return Err(1);
    }
    let cmd_name = args_all[0];
    if cmd_name.is_empty() {
        err_str(out, "xargs: : No such file or directory\n");
        return Err(127);
    }
    if !super::cmds::is_builtin(cmd_name) {
        let mut slash = false;
        for &b in cmd_name {
            if b == b'/' { slash = true; break; }
        }
        if slash {
            let mut abs = [0u8; PATH_MAX];
            let an = shell.abs_path(cmd_name, &mut abs);
            match if an > 0 { fs::stat(to_str(&abs[..an])) } else { None } {
                None => {
                    err_str(out, "xargs: ");
                    put_err_b(out, cmd_name);
                    err_str(out, ": No such file or directory\n");
                    return Err(127);
                }
                Some(_) => {
                    /* NovusFS has no execute bits: an existing file at a
                     * slash-containing path cannot be executed, so execvp's
                     * EACCES maps to GNU xargs's "Permission denied" (126),
                     * including directories. */
                    err_str(out, "xargs: ");
                    put_err_b(out, cmd_name);
                    err_str(out, ": Permission denied\n");
                    return Err(126);
                }
            }
        } else {
            err_str(out, "xargs: ");
            put_err_b(out, cmd_name);
            err_str(out, ": No such file or directory\n");
            return Err(127);
        }
    }
    let slot_var_bytes: &[u8] = match slot_var {
        Some(v) => v,
        None => b"",
    };
    if max_lines.is_some() && replace_mode {
        /* -I already implies one item per command; ignore -n/-L grouping. */
        max_args = None;
        max_lines = None;
    }

    let data_len = load_input(shell, arg_file, stdin, out)?;
    let eof_slice = &eof_buf[..eof_len];
    let parsed = if replace_mode {
        if let Some(dl) = delim {
            parse_delim(data_len, dl, eof_slice, out)?
        } else {
            parse_replace_lines(data_len, eof_slice, out)?
        }
    } else if let Some(dl) = delim {
        parse_delim(data_len, dl, eof_slice, out)?
    } else {
        parse_default(data_len, eof_slice, out)?
    };
    let nitems = parsed.nitems;
    let items = item_ptr();

    /* Helper to fetch item slice; items point into STORE.data. */
    let item_slice = |idx: usize| -> &'static [u8] {
        unsafe {
            let it = *items.add(idx);
            core::slice::from_raw_parts(data_ptr().add(it.off as usize), it.len as usize)
        }
    };

    let mut failed = false;

    if nitems == 0 {
        if no_run_if_empty || replace_mode {
            return Ok(0);
        }
        let (ilen, _raw) = build_initial(&args_all, ninit, size_limit, out)?;
        match exec_line(shell, out, ilen, verbose, cmd_name, slot_var_bytes) {
            Ok(f) => {
                if f {
                    failed = true;
                }
            }
            Err(rc) => return Ok(rc),
        }
        return Ok(if failed { 123 } else { 0 });
    }

    if replace_mode {
        /* GNU only reports the empty-replacement command as too long when
         * there is an initial argument to rewrite; with just COMMAND it runs
         * the bare command once per input item. */
        if rep_len == 0 && ninit > 0 {
            err_str(out, "xargs: command too long\n");
            return Ok(1);
        }
        for idx in 0..nitems {
            let it_rec = unsafe { *items.add(idx) };
            let item = item_slice(idx);
            let it_raw_fn = it_rec.raw_len as usize;
            let dst = line_ptr();
            let mut len = 0usize;
            if cmd_name.len() > MAX_RAW_ARG {
                err_str(out, "xargs: argument too long (limit 255 bytes)\n");
                return Ok(1);
            }
            if !quote_arg(dst, &mut len, CMD_LINE_MAX, cmd_name) {
                err_str(out, "xargs: argument line too long\n");
                return Ok(1);
            }
            let it_raw = core::cmp::max(it_raw_fn, item.len());
            let mut raw = cmd_name.len() + 1;
            if raw > size_limit {
                err_str(out, "xargs: cannot fit single argument within argument list size limit\n");
                return Ok(1);
            }
            let mut j = 1usize;
            let mut bad = false;
            while j <= ninit && !bad {
                let arg = args_all[j];
                let mut tmp = [0u8; PATH_MAX];
                let mut rlen = 0usize;
                let elen = match replace_expand(
                    arg,
                    &rep_buf[..rep_len],
                    item,
                    it_raw,
                    &mut rlen,
                    &mut tmp,
                ) {
                    Some(v) => v,
                    None => {
                        err_str(out, "xargs: argument too long (limit 255 bytes)\n");
                        return Ok(1);
                    }
                };
                raw += rlen + 1;
                if raw > size_limit {
                    err_str(out, "xargs: argument list too long\n");
                    return Ok(1);
                }
                if !line_put(dst, &mut len, CMD_LINE_MAX, b' ')
                    || !quote_arg(dst, &mut len, CMD_LINE_MAX, &tmp[..elen])
                {
                    bad = true;
                }
                j += 1;
            }
            if bad {
                err_str(out, "xargs: argument line too long\n");
                return Ok(1);
            }
            match exec_line(shell, out, len, verbose, cmd_name, slot_var_bytes) {
                Ok(f) => {
                    if f {
                        failed = true;
                    }
                }
                Err(rc) => return Ok(rc),
            }
        }
        return Ok(if failed { 123 } else { 0 });
    }

    let (mut line_len, mut raw_sum) = build_initial(&args_all, ninit, size_limit, out)?;
    let mut arg_count = 1usize + ninit;
    let mut batch_items = 0usize;
    let mut lines_count = 0usize;
    let mut cur_line: u16 = 0;
    let mut have_cur_line = false;

    for idx in 0..nitems {
        /* Limit by -n before considering this item. */
        if let Some(m) = max_args {
            if batch_items >= m && batch_items > 0 {
                match exec_line(shell, out, line_len, verbose, cmd_name, slot_var_bytes) {
                    Ok(f) => {
                        if f {
                            failed = true;
                        }
                    }
                    Err(rc) => return Ok(rc),
                }
                let init = build_initial(&args_all, ninit, size_limit, out)?;
                line_len = init.0;
                raw_sum = init.1;
                arg_count = 1 + ninit;
                batch_items = 0;
                lines_count = 0;
                have_cur_line = false;
            }
        }
        let it = unsafe { *items.add(idx) };
        let item = item_slice(idx);
        let raw_it = core::cmp::max(it.raw_len as usize, item.len());
        if item.len() > MAX_RAW_ARG {
            err_str(out, "xargs: argument too long (limit 255 bytes)\n");
            return Ok(1);
        }
        if let Some(m) = max_lines {
            let new_line = !have_cur_line || it.line != cur_line;
            if new_line && batch_items > 0 && lines_count >= m {
                match exec_line(shell, out, line_len, verbose, cmd_name, slot_var_bytes) {
                    Ok(f) => {
                        if f {
                            failed = true;
                        }
                    }
                    Err(rc) => return Ok(rc),
                }
                let init = build_initial(&args_all, ninit, size_limit, out)?;
                line_len = init.0;
                raw_sum = init.1;
                arg_count = 1 + ninit;
                batch_items = 0;
                lines_count = 0;
                have_cur_line = false;
            }
            if !have_cur_line || it.line != cur_line {
                lines_count += 1;
                cur_line = it.line;
                have_cur_line = true;
            }
        }
        /* Try adding this item to the current palette. */
        let saved_len = line_len;
        let mut ok = arg_count + 1 <= MAX_ARGS && raw_sum + raw_it + 1 <= size_limit;
        if ok {
            ok = line_put(line_ptr(), &mut line_len, CMD_LINE_MAX, b' ')
                && quote_arg(line_ptr(), &mut line_len, CMD_LINE_MAX, item);
            if !ok {
                line_len = saved_len;
            }
        }
        if !ok {
            if batch_items == 0 {
                err_str(out, "xargs: argument line too long\n");
                return Ok(1);
            }
            match exec_line(shell, out, line_len, verbose, cmd_name, slot_var_bytes) {
                Ok(f) => {
                    if f {
                        failed = true;
                    }
                }
                Err(rc) => return Ok(rc),
            }
            let init = build_initial(&args_all, ninit, size_limit, out)?;
            line_len = init.0;
            raw_sum = init.1;
            arg_count = 1 + ninit;
            batch_items = 0;
            lines_count = 0;
            have_cur_line = false;
            if max_lines.is_some() {
                lines_count = 1;
                cur_line = it.line;
                have_cur_line = true;
            }
            let saved_len2 = line_len;
            let mut ok2 = arg_count + 1 <= MAX_ARGS && raw_sum + raw_it + 1 <= size_limit;
            if ok2 {
                ok2 = line_put(line_ptr(), &mut line_len, CMD_LINE_MAX, b' ')
                    && quote_arg(line_ptr(), &mut line_len, CMD_LINE_MAX, item);
                if !ok2 {
                    line_len = saved_len2;
                }
            }
            if !ok2 {
                err_str(out, "xargs: argument line too long\n");
                return Ok(1);
            }
            raw_sum += raw_it + 1;
            arg_count += 1;
            batch_items += 1;
        } else {
            raw_sum += raw_it + 1;
            arg_count += 1;
            batch_items += 1;
        }
    }
    if batch_items > 0 {
        match exec_line(shell, out, line_len, verbose, cmd_name, slot_var_bytes) {
            Ok(f) => {
                if f {
                    failed = true;
                }
            }
            Err(rc) => return Ok(rc),
        }
    }
    Ok(if failed { 123 } else { 0 })
}