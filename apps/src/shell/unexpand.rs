//! `unexpand`: convert spaces to tabs.
//!
//! By default only leading blanks on each line are converted; `-a` converts
//! blanks everywhere and `--first-only` forces the leading-only mode even
//! when `-a` or `-t` appears on the command line (GNU unexpand semantics).
//! `-t` uses the same tab-stop list syntax as `expand`, including `/N` and
//! `+N`. Runs of spaces and existing tabs are re-encoded greedily so the
//! resulting expanded columns are unchanged; blank runs that fall after the
//! last explicit stop are left as spaces.

use super::{to_str, Cmd, Sink, Shell, Stdin, PATH_MAX};
use super::expand::{append_tabs_arg, emit_spaces, tab_error, TabStops};
use crate::fs;

const UNEXPAND_TRY: &[u8] = b"Try 'unexpand --help' for more information.\n";
const UNEXPAND_HELP: &[u8] = b"Usage: unexpand [OPTION]... [FILE]...\nConvert blanks in each FILE to tabs, writing to standard output.\n\nWith no FILE, or when FILE is -, read standard input.\n\nMandatory arguments to long options are mandatory for short options too.\n  -a, --all        convert all blanks, instead of just initial blanks\n      --first-only  convert only leading sequences of blanks (overrides -a)\n  -t, --tabs=N     have tabs N characters apart instead of 8 (enables -a)\n  -t, --tabs=LIST  use comma separated list of tab positions\n                     The last specified position can be prefixed with '/'\n                     to specify a tab size to use after the last\n                     explicitly specified tab stop.  Also a prefix of '+'\n                     can be used to align remaining tab stops relative to\n                     the last specified tab stop instead of the first column\n      --help     display this help and exit\n      --version  output version information and exit\n\nGNU coreutils online help: <https://www.gnu.org/software/coreutils/>\nReport any translation bugs to <https://translationproject.org/team/>\nFull documentation <https://www.gnu.org/software/coreutils/unexpand>\nor available locally via: info '(coreutils) unexpand invocation'\n";
const UNEXPAND_LONG: &[(&[u8], u8, bool)] = &[
    (b"tabs", b't', true),
    (b"all", b'a', false),
    (b"first-only", b'f', false),
    (b"help", b'?', false),
    (b"version", b'V', false),
];

fn puts(out: &mut dyn Sink, s: &str) {
    out.write(s.as_bytes());
}

fn putb(out: &mut dyn Sink, b: &[u8]) {
    out.write(b);
}

struct Unexpander {
    tabs: TabStops,
    all_blanks: bool,
    /* State reset at each newline, following GNU unexpand's per-line loop. */
    convert: bool,
    column: u64,
    one_blank_before_tab_stop: bool,
    first_blank_len: usize,
    prev_blank: bool,
    pending: usize,
    pending_first_tab: bool,
}

impl Unexpander {
    fn new(tabs: TabStops, all_blanks: bool) -> Unexpander {
        Unexpander {
            tabs,
            all_blanks,
            convert: true,
            column: 0,
            one_blank_before_tab_stop: false,
            first_blank_len: 0,
            prev_blank: true,
            pending: 0,
            pending_first_tab: false,
        }
    }

    fn reset_line(&mut self) {
        self.convert = true;
        self.column = 0;
        self.one_blank_before_tab_stop = false;
        self.first_blank_len = 0;
        self.prev_blank = true;
        self.pending = 0;
        self.pending_first_tab = false;
    }

    /* Flush pending blanks the way GNU unexpand does: if the first blank
     * landed exactly on a tab stop and more blanks followed, replace that
     * first blank with a tab; otherwise emit the pending bytes verbatim
     * (with a leading tab if pending_blank[0] was overwritten). */
    fn flush_pending(&mut self, out: &mut dyn Sink) {
        if self.pending == 0 {
            self.pending_first_tab = false;
            return;
        }
        let mut n = self.pending;
        if self.one_blank_before_tab_stop && self.first_blank_len < n {
            out.write(b"\t");
            n -= self.first_blank_len;
            emit_spaces(out, n as u64);
        } else {
            if self.pending_first_tab {
                out.write(b"\t");
                n -= 1;
            }
            if n > 0 {
                emit_spaces(out, n as u64);
            }
        }
        self.pending = 0;
        self.pending_first_tab = false;
        self.one_blank_before_tab_stop = false;
    }

    fn feed(&mut self, data: &[u8], out: &mut dyn Sink) {
        let mut i = 0usize;
        while i < data.len() {
            let b = data[i];
            i += 1;
            let mut emit = true;
            if self.convert {
                let blank = b == b' ' || b == b'\t';
                if blank {
                    let (next_tab, last_tab) = self.tabs.next_with_last(self.column);
                    if last_tab {
                        self.convert = false;
                    }
                    if self.convert {
                        if b == b'\t' {
                            self.column = next_tab;
                            if self.pending > 0 {
                                self.pending_first_tab = true;
                            }
                        } else {
                            self.column = self.column.saturating_add(1);
                            if !(self.prev_blank && self.column >= next_tab) {
                                if self.column == next_tab {
                                    self.one_blank_before_tab_stop = true;
                                    self.first_blank_len = 1;
                                }
                                if self.pending == 0 {
                                    self.pending_first_tab = false;
                                }
                                self.pending += 1;
                                self.prev_blank = true;
                                continue;
                            }
                            /* Replace the pending blanks by a tab or two;
                             * GNU drops the current blank byte (g.len=0). */
                            out.write(b"\t");
                            self.pending_first_tab = true;
                            emit = false;
                        }
                        /* Discard pending blanks unless it was a single
                         * blank just before the previous tab stop. */
                        self.pending = if self.one_blank_before_tab_stop { 1 } else { 0 };
                        if self.pending == 0 {
                            self.pending_first_tab = false;
                        }
                    }
                    self.flush_pending(out);
                    self.prev_blank = true;
                    self.convert = self.convert && (self.all_blanks || true);
                } else if b == b'\x08' {
                    self.column = self.column.saturating_sub(1);
                    self.flush_pending(out);
                    self.prev_blank = false;
                    self.convert = self.convert && self.all_blanks;
                } else {
                    self.column = self.column.saturating_add(1);
                    self.flush_pending(out);
                    self.prev_blank = false;
                    self.convert = self.convert && self.all_blanks;
                }
            }
            if emit {
                out.write(&[b]);
            }
            if b == b'\n' {
                self.reset_line();
            }
        }
    }

    fn finish(&mut self, out: &mut dyn Sink) {
        self.flush_pending(out);
    }
}

fn unexpand_fd(u: &mut Unexpander, fd: u64, out: &mut dyn Sink) -> i32 {
    let mut buf = [0u8; 4096];
    loop {
        let r = fs::read(fd, &mut buf);
        if r < 0 {
            puts(out, "unexpand: read error\n");
            return 1;
        }
        if r == 0 {
            return 0;
        }
        u.feed(&buf[..r as usize], out);
    }
}

fn unexpand_stdin(stdin: &mut Stdin, u: &mut Unexpander, out: &mut dyn Sink) -> i32 {
    let mut buf = [0u8; 4096];
    loop {
        let n = stdin.read(&mut buf);
        if n == 0 {
            return 0;
        }
        u.feed(&buf[..n], out);
    }
}

pub(super) fn cmd_unexpand(
    shell: &mut Shell,
    cmd: &Cmd,
    stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    let mut tabs = TabStops::default8();
    let mut all_blanks = false;
    let mut first_only = false;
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
            for &(n, ch, needs) in UNEXPAND_LONG {
                if n.starts_with(name) {
                    count += 1;
                    if found.is_none() {
                        found = Some((n, ch, needs));
                    }
                }
            }
            if count == 0 {
                puts(out, "unexpand: unrecognized option '");
                putb(out, a);
                puts(out, "'\n");
                out.write(UNEXPAND_TRY);
                return 1;
            }
            if count > 1 {
                puts(out, "unexpand: option '");
                putb(out, a);
                puts(out, "' is ambiguous; possibilities:");
                for &(n, _, _) in UNEXPAND_LONG {
                    if n.starts_with(name) {
                        puts(out, " '--");
                        putb(out, n);
                        puts(out, "'");
                    }
                }
                puts(out, "\n");
                out.write(UNEXPAND_TRY);
                return 1;
            }
            let (canonical, which, needs_val) = found.unwrap();
            if !needs_val && eq.is_some() {
                puts(out, "unexpand: option '--");
                putb(out, canonical);
                puts(out, "' doesn't allow an argument\n");
                out.write(UNEXPAND_TRY);
                return 1;
            }
            if which == b'?' {
                out.write(UNEXPAND_HELP);
                return 0;
            }
            if which == b'V' {
                puts(out, "unexpand (Novus OS nsh) 1.0\n");
                return 0;
            }
            if which == b'f' {
                first_only = true;
                all_blanks = false;
            } else if which == b'a' {
                if !first_only {
                    all_blanks = true;
                }
            } else {
                let val: &[u8];
                if let Some(v) = eq {
                    val = v;
                } else if i + 1 < cmd.argc {
                    i += 1;
                    val = cmd.argv[i];
                } else {
                    puts(out, "unexpand: option '--tabs' requires an argument\n");
                    out.write(UNEXPAND_TRY);
                    return 1;
                }
                if !append_tabs_arg(out, "unexpand", &mut tabs, val) {
                    return 1;
                }
                if !first_only {
                    all_blanks = true;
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
                    b'a' => {
                        if !first_only {
                            all_blanks = true;
                        }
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
                            puts(out, "unexpand: option requires an argument -- 't'\n");
                            out.write(UNEXPAND_TRY);
                            return 1;
                        }
                        if !append_tabs_arg(out, "unexpand", &mut tabs, val) {
                            return 1;
                        }
                        if !first_only {
                            all_blanks = true;
                        }
                        j = a.len();
                    }
                    _ => {
                        puts(out, "unexpand: invalid option -- '");
                        out.write(&[ch]);
                        puts(out, "'\n");
                        out.write(UNEXPAND_TRY);
                        return 1;
                    }
                }
            }
            i += 1;
            continue;
        }
        if nfiles >= files.len() {
            puts(out, "unexpand: too many files\n");
            return 1;
        }
        files[nfiles] = a;
        nfiles += 1;
        i += 1;
    }

    if let Err(e) = tabs.validate() {
        tab_error(out, "unexpand", e, b"");
        return 1;
    }
    let mut u = Unexpander::new(tabs, all_blanks);
    if nfiles == 0 {
        let rc = unexpand_stdin(stdin, &mut u, out);
        u.finish(out);
        return rc;
    }
    let mut status = 0;
    let mut k = 0usize;
    while k < nfiles {
        let a = files[k];
        if a == b"-" {
            let rc = unexpand_stdin(stdin, &mut u, out);
            if rc != 0 {
                status = rc;
            }
            k += 1;
            continue;
        }
        if a.is_empty() {
            puts(out, "unexpand: '': No such file or directory\n");
            status = 1;
            k += 1;
            continue;
        }
        let mut abs = [0u8; PATH_MAX];
        let n = shell.abs_path(a, &mut abs);
        if n == 0 {
            puts(out, "unexpand: bad path\n");
            status = 1;
            k += 1;
            continue;
        }
        let ap = to_str(&abs[..n]);
        match fs::stat(ap) {
            Some(st) if st.mode == fs::MODE_DIR => {
                puts(out, "unexpand: ");
                putb(out, a);
                puts(out, ": Is a directory\n");
                status = 1;
                k += 1;
                continue;
            }
            None => {
                puts(out, "unexpand: ");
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
                puts(out, "unexpand: ");
                putb(out, a);
                puts(out, ": No such file or directory\n");
                status = 1;
                k += 1;
                continue;
            }
        };
        let rc = unexpand_fd(&mut u, fd, out);
        fs::close(fd);
        if rc != 0 {
            status = rc;
        }
        k += 1;
    }
    u.finish(out);
    status
}
