//! `expand`: convert tabs to spaces.
//!
//! Tabs advance to the next tab stop, eight columns apart by default. `-t`
//! accepts a comma/whitespace separated stop list, including the `/N` and
//! `+N` repeat forms: `/N` repeats every N columns aligned to the origin,
//! `+N` repeats every N columns after the last explicit stop. With `-i`,
//! tabs after a non-blank byte on the same line are copied through unchanged.
//! Newline resets the column counter and backspace decrements it; other bytes
//! (including carriage return) advance it by one column, matching GNU expand.

use super::{to_str, Cmd, Sink, Shell, Stdin, PATH_MAX};
use crate::fs;

const EXPAND_TRY: &[u8] = b"Try 'expand --help' for more information.\n";
const EXPAND_HELP: &[u8] = b"Usage: expand [OPTION]... [FILE]...\nConvert tabs in each FILE to spaces, writing to standard output.\n\nWith no FILE, or when FILE is -, read standard input.\n\nMandatory arguments to long options are mandatory for short options too.\n  -i, --initial    do not convert tabs after non blanks\n  -t, --tabs=N     have tabs N characters apart, not 8\n  -t, --tabs=LIST  use comma separated list of tab positions\n                     The last specified position can be prefixed with '/'\n                     to specify a tab size to use after the last\n                     explicitly specified tab stop.  Also a prefix of '+'\n                     can be used to align remaining tab stops relative to\n                     the last specified tab stop instead of the first column\n      --help     display this help and exit\n      --version  output version information and exit\n\nGNU coreutils online help: <https://www.gnu.org/software/coreutils/>\nReport any translation bugs to <https://translationproject.org/team/>\nFull documentation <https://www.gnu.org/software/coreutils/expand>\nor available locally via: info '(coreutils) expand invocation'\n";
const EXPAND_LONG: &[(&[u8], u8, bool)] = &[
    (b"tabs", b't', true),
    (b"initial", b'i', false),
    (b"help", b'?', false),
    (b"version", b'V', false),
];
pub(super) const MAX_TABS: usize = 512;

#[derive(Clone, Copy)]
pub(super) enum TabError {
    Zero,
    Ascending,
    TooMany,
    /* Byte offset and length of the overflowing digit run in the raw list. */
    TooLarge(usize, usize),
    Invalid,
    DuplicateExtend,
    DuplicateIncrement,
    MutuallyExclusive,
}

#[derive(Clone, Copy)]
pub(super) struct TabStops {
    stops: [u64; MAX_TABS],
    n: usize,
    /* `/N`: repeat every N columns after the explicit stops run out. */
    extend_size: u64,
    /* `+N`: repeat every N columns starting at the last explicit stop. */
    increment_size: u64,
}

impl TabStops {
    pub(super) fn default8() -> Self {
        TabStops { stops: [0; MAX_TABS], n: 0, extend_size: 0, increment_size: 0 }
    }

    /* GNU finalize_tab_stops: a lone explicit value (or a lone /N or +N
       with no explicit stops) means a uniform tab size; multiple explicit
       values form a finite stop list. */
    fn uniform_size(&self) -> u64 {
        if self.n == 1 && self.extend_size == 0 && self.increment_size == 0 {
            self.stops[0]
        } else if self.n == 0 {
            if self.extend_size != 0 {
                self.extend_size
            } else if self.increment_size != 0 {
                self.increment_size
            } else {
                8
            }
        } else {
            0
        }
    }

    fn next_column(&self, col: u64) -> Option<u64> {
        let uniform = self.uniform_size();
        if uniform != 0 {
            return Some(col.saturating_add(uniform - col % uniform));
        }
        let mut i = 0usize;
        while i < self.n {
            if self.stops[i] > col {
                return Some(self.stops[i]);
            }
            i += 1;
        }
        if self.extend_size != 0 {
            let step = self.extend_size;
            return Some(col.saturating_add(step - col % step));
        }
        if self.increment_size != 0 && self.n > 0 {
            let step = self.increment_size;
            let last = self.stops[self.n - 1];
            return Some(col.saturating_add(step - (col.saturating_sub(last)) % step));
        }
        None
    }

    /// First tab stop strictly greater than `col`, if there is one.
    pub(super) fn next_after(&self, col: u64) -> Option<u64> {
        self.next_column(col)
    }

    /// Like `next_after`, but also reports GNU's `last_tab` flag when the
    /// column is past a finite explicit stop list with no `/N` or `+N`
    /// continuation.  `unexpand` turns conversion off for the rest of the
    /// line in that case.
    pub(super) fn next_with_last(&self, col: u64) -> (u64, bool) {
        match self.next_column(col) {
            Some(v) => (v, false),
            None => (col.saturating_add(1), true),
        }
    }

    /// Append one `--tabs` / `-t` list to the accumulated tab-stop state,
    /// matching GNU's global accumulation across repeated options. Zero and
    /// ascending checks are deferred to `validate` (GNU finalize_tab_stops);
    /// a `/N` or `+N` specifier must be the final token of its own list and
    /// may only be committed once globally.
    pub(super) fn parse_into(&mut self, list: &[u8]) -> Result<(), TabError> {
        let mut extend_flag = false;
        let mut increment_flag = false;
        let mut i = 0usize;
        while i < list.len() {
            while i < list.len() && (list[i] == b',' || list[i] == b' ' || list[i] == b'\t') {
                i += 1;
            }
            if i >= list.len() {
                break;
            }
            let start = i;
            while i < list.len() && list[i] != b',' && list[i] != b' ' && list[i] != b'\t' {
                i += 1;
            }
            let tok = &list[start..i];
            let (prefix, digits): (u8, &[u8]) = if tok[0] == b'/' || tok[0] == b'+' {
                (tok[0], &tok[1..])
            } else {
                (0, tok)
            };
            if digits.is_empty() {
                return Err(TabError::Invalid);
            }
            let digit_start = if prefix != 0 { start + 1 } else { start };
            let mut v: u64 = 0;
            let mut k = 0usize;
            while k < digits.len() {
                let b = digits[k];
                if b < b'0' || b > b'9' {
                    return Err(TabError::Invalid);
                }
                v = match v.checked_mul(10)
                    .and_then(|x| x.checked_add((b - b'0') as u64))
                {
                    Some(n) => n,
                    None => return Err(TabError::TooLarge(digit_start, digits.len())),
                };
                k += 1;
            }
            if prefix == b'/' {
                extend_flag = true;
                increment_flag = false;
            } else if prefix == b'+' {
                increment_flag = true;
                extend_flag = false;
            }
            /* GNU parse_tab_stops leaves the /+ flag set across commas. */
            if extend_flag {
                if self.extend_size != 0 {
                    return Err(TabError::DuplicateExtend);
                }
                self.extend_size = v;
            } else if increment_flag {
                if self.increment_size != 0 {
                    return Err(TabError::DuplicateIncrement);
                }
                self.increment_size = v;
            } else {
                if self.n >= MAX_TABS {
                    return Err(TabError::TooMany);
                }
                self.stops[self.n] = v;
                self.n += 1;
            }
        }
        Ok(())
    }

    /// GNU validate_tab_stops: nonzero and strictly ascending explicit stops,
    /// then mutual exclusivity of `/` and `+`.
    pub(super) fn validate(&self) -> Result<(), TabError> {
        let mut prev = 0u64;
        for k in 0..self.n {
            let v = self.stops[k];
            if v == 0 {
                return Err(TabError::Zero);
            }
            if k > 0 && v <= prev {
                return Err(TabError::Ascending);
            }
            prev = v;
        }
        if self.extend_size != 0 && self.increment_size != 0 {
            return Err(TabError::MutuallyExclusive);
        }
        Ok(())
    }

    /// Parse one standalone `--tabs` list (single-option compatibility).
    pub(super) fn parse(list: &[u8]) -> Result<Self, TabError> {
        let mut out = TabStops::default8();
        out.parse_into(list)?;
        out.validate()?;
        Ok(out)
    }
}

fn puts(out: &mut dyn Sink, s: &str) {
    out.write(s.as_bytes());
}

fn putb(out: &mut dyn Sink, b: &[u8]) {
    out.write(b);
}

pub(super) fn emit_spaces(out: &mut dyn Sink, mut n: u64) {
    const SPACES: &[u8] = b"                ";
    while n > 0 {
        let take = if n > SPACES.len() as u64 { SPACES.len() } else { n as usize };
        out.write(&SPACES[..take]);
        n -= take as u64;
    }
}

struct Expander {
    tabs: TabStops,
    initial_only: bool,
    col: u64,
    leading: bool,
}

impl Expander {
    fn feed(&mut self, data: &[u8], out: &mut dyn Sink) {
        let mut i = 0usize;
        while i < data.len() {
            let b = data[i];
            match b {
                b'\n' => {
                    out.write(b"\n");
                    self.col = 0;
                    self.leading = true;
                }
                b'\t' => {
                    let target = match self.tabs.next_after(self.col) {
                        Some(t) => t,
                        None => self.col.saturating_add(1),
                    };
                    if !self.initial_only || self.leading {
                        emit_spaces(out, target - self.col);
                    } else {
                        out.write(b"\t");
                    }
                    self.col = target;
                }
                b'\x08' => {
                    out.write(&[b]);
                    self.col = self.col.saturating_sub(1);
                    self.leading = false;
                }
                b' ' => {
                    out.write(&[b]);
                    self.col = self.col.saturating_add(1);
                }
                _ => {
                    out.write(&[b]);
                    self.col = self.col.saturating_add(1);
                    self.leading = false;
                }
            }
            i += 1;
        }
    }
}

fn expand_fd(exp: &mut Expander, fd: u64, out: &mut dyn Sink) -> i32 {
    let mut buf = [0u8; 4096];
    loop {
        let r = fs::read(fd, &mut buf);
        if r < 0 {
            puts(out, "expand: read error\n");
            return 1;
        }
        if r == 0 {
            return 0;
        }
        exp.feed(&buf[..r as usize], out);
    }
}

fn expand_stdin(stdin: &mut Stdin, exp: &mut Expander, out: &mut dyn Sink) -> i32 {
    let mut buf = [0u8; 4096];
    loop {
        let n = stdin.read(&mut buf);
        if n == 0 {
            return 0;
        }
        exp.feed(&buf[..n], out);
    }
}

pub(super) fn tab_error(out: &mut dyn Sink, prog: &str, kind: TabError, raw: &[u8]) {
    match kind {
        TabError::Zero => {
            puts(out, prog);
            puts(out, ": tab size cannot be 0\n");
        }
        TabError::Ascending => {
            puts(out, prog);
            puts(out, ": tab sizes must be ascending\n");
        }
        TabError::TooMany => {
            puts(out, prog);
            puts(out, ": too many tab stops\n");
        }
        TabError::TooLarge(start, len) => {
            puts(out, prog);
            puts(out, ": tab stop is too large '");
            let end = core::cmp::min(raw.len(), start.saturating_add(len));
            if start < end {
                putb(out, &raw[start..end]);
            }
            puts(out, "'\n");
        }
        TabError::Invalid => {
            puts(out, prog);
            puts(out, ": tab size contains invalid character(s): '");
            putb(out, raw);
            puts(out, "'\n");
        }
        TabError::DuplicateExtend => {
            puts(out, prog);
            puts(out, ": '/' specifier only allowed with the last value\n");
        }
        TabError::DuplicateIncrement => {
            puts(out, prog);
            puts(out, ": '+' specifier only allowed with the last value\n");
        }
        TabError::MutuallyExclusive => {
            puts(out, prog);
            puts(out, ": '/' specifier is mutually exclusive with '+'\n");
        }
    }
}

pub(super) fn append_tabs_arg(
    out: &mut dyn Sink,
    prog: &str,
    tabs: &mut TabStops,
    raw: &[u8],
) -> bool {
    match tabs.parse_into(raw) {
        Ok(()) => true,
        Err(e) => {
            tab_error(out, prog, e, raw);
            false
        }
    }
}

pub(super) fn cmd_expand(
    shell: &mut Shell,
    cmd: &Cmd,
    stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    let mut tabs = TabStops::default8();
    let mut initial_only = false;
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
        if !only_operands && a.len() > 1 && a[0] == b'-' && a[1] == b'-' {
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
            let mut found: Option<(&[u8], u8, bool)> = None;
            let mut count = 0usize;
            for &(n, ch, needs) in EXPAND_LONG {
                if n.starts_with(name) {
                    count += 1;
                    if found.is_none() {
                        found = Some((n, ch, needs));
                    }
                }
            }
            if count == 0 {
                puts(out, "expand: unrecognized option '");
                putb(out, a);
                puts(out, "'\n");
                out.write(EXPAND_TRY);
                return 1;
            }
            if count > 1 {
                puts(out, "expand: option '");
                putb(out, a);
                puts(out, "' is ambiguous; possibilities:");
                for &(n, _, _) in EXPAND_LONG {
                    if n.starts_with(name) {
                        puts(out, " '--");
                        putb(out, n);
                        puts(out, "'");
                    }
                }
                puts(out, "\n");
                out.write(EXPAND_TRY);
                return 1;
            }
            let (canonical, which, needs_val) = found.unwrap();
            if !needs_val && eq.is_some() {
                puts(out, "expand: option '--");
                putb(out, canonical);
                puts(out, "' doesn't allow an argument\n");
                out.write(EXPAND_TRY);
                return 1;
            }
            if which == b'?' {
                out.write(EXPAND_HELP);
                return 0;
            }
            if which == b'V' {
                puts(out, "expand (Novus OS nsh) 1.0\n");
                return 0;
            }
            if which == b'i' {
                initial_only = true;
            } else {
                let val: &[u8];
                if let Some(v) = eq {
                    val = v;
                } else if i + 1 < cmd.argc {
                    i += 1;
                    val = cmd.argv[i];
                } else {
                    puts(out, "expand: option '--tabs' requires an argument\n");
                    out.write(EXPAND_TRY);
                    return 1;
                }
                if !append_tabs_arg(out, "expand", &mut tabs, val) {
                    return 1;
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
                    b'i' => {
                        initial_only = true;
                        j += 1;
                    }
                    b't' => {
                        let val: &[u8];
                        if j + 1 < a.len() {
                            val = &a[j + 1..];
                        } else if i + 1 < cmd.argc {
                            i += 1;
                            val = cmd.argv[i];
                        } else {
                            puts(out, "expand: option requires an argument -- 't'\n");
                            out.write(EXPAND_TRY);
                            return 1;
                        }
                        if !append_tabs_arg(out, "expand", &mut tabs, val) {
                            return 1;
                        }
                        j = a.len();
                    }
                    _ => {
                        puts(out, "expand: invalid option -- '");
                        out.write(&[ch]);
                        puts(out, "'\n");
                        out.write(EXPAND_TRY);
                        return 1;
                    }
                }
            }
            i += 1;
            continue;
        }
        if nfiles >= files.len() {
            puts(out, "expand: too many files\n");
            return 1;
        }
        files[nfiles] = a;
        nfiles += 1;
        i += 1;
    }

    if let Err(e) = tabs.validate() {
        tab_error(out, "expand", e, b"");
        return 1;
    }
    let mut exp = Expander {
        tabs,
        initial_only,
        col: 0,
        leading: true,
    };
    if nfiles == 0 {
        return expand_stdin(stdin, &mut exp, out);
    }
    let mut status = 0;
    let mut k = 0usize;
    while k < nfiles {
        let a = files[k];
        if a == b"-" {
            let rc = expand_stdin(stdin, &mut exp, out);
            if rc != 0 {
                status = rc;
            }
            k += 1;
            continue;
        }
        if a.is_empty() {
            puts(out, "expand: '': No such file or directory\n");
            status = 1;
            k += 1;
            continue;
        }
        let mut abs = [0u8; PATH_MAX];
        let n = shell.abs_path(a, &mut abs);
        if n == 0 {
            puts(out, "expand: bad path\n");
            status = 1;
            k += 1;
            continue;
        }
        let ap = to_str(&abs[..n]);
        match fs::stat(ap) {
            Some(st) if st.mode == fs::MODE_DIR => {
                puts(out, "expand: ");
                putb(out, a);
                puts(out, ": Is a directory\n");
                status = 1;
                k += 1;
                continue;
            }
            None => {
                puts(out, "expand: ");
                putb(out, a);
                puts(out, ": No such file or directory\n");
                status = 1;
                k += 1;
                continue;
            }
            Some(_) => {}
        }
        let fd = match fs::open(ap, false) {
            Some(f) => f,
            None => {
                puts(out, "expand: ");
                putb(out, a);
                puts(out, ": No such file or directory\n");
                status = 1;
                k += 1;
                continue;
            }
        };
        let rc = expand_fd(&mut exp, fd, out);
        fs::close(fd);
        if rc != 0 {
            status = rc;
        }
        k += 1;
    }
    status
}
