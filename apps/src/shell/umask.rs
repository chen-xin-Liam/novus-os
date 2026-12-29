//! `umask`: display or set the shell's file-creation mode mask.
//!
//! NovusFS keeps a flat permission model, so the saved mask is shell state
//! used by scripts (`umask`, `umask -S`, `umask -p`, numeric and symbolic
//! assignments) rather than an enforcement knob in the VFS.  The grammar and
//! output follow the POSIX/bash builtin: numeric modes are octal (up to four
//! digits), symbolic modes modify the *allowed* permission set (the inverse
//! of the mask), and `-S` prints that set as `u=...,g=...,o=...`.

use super::{Cmd, Shell, Sink, Stdin};

const UMASK_USAGE: &str = "umask [-p] [-S] [mode]";

fn puts(out: &mut dyn Sink, s: &str) {
    out.write(s.as_bytes());
}

fn put_octal(out: &mut dyn Sink, mask: u16) {
    let m = (mask & 0o7777) as u32;
    let d0 = (m >> 9) & 7;
    let d1 = (m >> 6) & 7;
    let d2 = (m >> 3) & 7;
    let d3 = m & 7;
    out.write(&[b'0' + d0 as u8, b'0' + d1 as u8, b'0' + d2 as u8, b'0' + d3 as u8]);
}

fn sym_part(out: &mut dyn Sink, allowed: u16, shift: u32) {
    let bits = (allowed >> shift) & 7;
    if bits & 4 != 0 { out.write(b"r"); }
    if bits & 2 != 0 { out.write(b"w"); }
    if bits & 1 != 0 { out.write(b"x"); }
}

fn print_mask(out: &mut dyn Sink, mask: u16, symbolic: bool, reusable: bool) {
    let allowed = (!mask) & 0o777;
    if symbolic {
        if reusable {
            puts(out, "umask -S ");
        }
        puts(out, "u=");
        sym_part(out, allowed, 6);
        puts(out, ",g=");
        sym_part(out, allowed, 3);
        puts(out, ",o=");
        sym_part(out, allowed, 0);
        puts(out, "\n");
    } else if reusable {
        puts(out, "umask ");
        put_octal(out, mask);
        puts(out, "\n");
    } else {
        put_octal(out, mask);
        puts(out, "\n");
    }
}

fn parse_octal(s: &[u8]) -> Option<u16> {
    if s.is_empty() || s.len() > 4 {
        return None;
    }
    let mut v: u32 = 0;
    for &c in s {
        if c < b'0' || c > b'7' {
            return None;
        }
        v = (v << 3) | (c - b'0') as u32;
    }
    if v > 0o7777 {
        return None;
    }
    /* bash normalises the special bits away: 7777/1777/2777 all leave 0777
     * and print as the usual four-digit 0xxx mask. */
    Some((v & 0o777) as u16)
}

/// GNU bash's symbolic-mode diagnostic names the offending byte, with a
/// NUL shown as `^@`. The old whole-mode message made it impossible to see
/// which character was rejected.
fn sym_bad(out: &mut dyn Sink, c: u8, what: &str) {
    puts(out, "umask: `");
    /* bash writes the offending byte verbatim, including NUL for a missing
     * character at the end of the mode. */
    putc_umask(out, c);
    puts(out, "': invalid symbolic mode ");
    puts(out, what);
    puts(out, "\n");
}

fn putc_umask(out: &mut dyn Sink, c: u8) {
    out.write(&[c]);
}

fn apply_symbolic(old_mask: u16, mode: &[u8], out: &mut dyn Sink) -> Option<u16> {
    let mut allowed = (!old_mask) & 0o777;
    if mode.is_empty() {
        sym_bad(out, 0, "operator");
        return None;
    }
    let mut i = 0usize;
    while i < mode.len() {
        let mut who: u16 = 0;
        let mut explicit_who = false;
        while i < mode.len() {
            match mode[i] {
                b'u' => { who |= 0o700; explicit_who = true; }
                b'g' => { who |= 0o070; explicit_who = true; }
                b'o' => { who |= 0o007; explicit_who = true; }
                b'a' => { who |= 0o777; explicit_who = true; }
                _ => break,
            }
            i += 1;
        }
        if !explicit_who {
            who = 0o777;
        }
        if i >= mode.len() {
            sym_bad(out, 0, "operator");
            return None;
        }
        let op = mode[i];
        if op != b'+' && op != b'-' && op != b'=' {
            sym_bad(out, op, "operator");
            return None;
        }
        i += 1;
        let mut perm: u16 = 0;
        while i < mode.len() && mode[i] != b',' {
            let base = match mode[i] {
                b'r' => 0o444,
                b'w' => 0o222,
                b'x' => 0o111,
                _ => {
                    sym_bad(out, mode[i], "character");
                    return None;
                }
            };
            perm |= base;
            i += 1;
        }
        let eff = perm & who;
        match op {
            b'+' => allowed |= eff,
            b'-' => allowed &= !eff,
            b'=' => allowed = (allowed & !who) | eff,
            _ => {}
        }
        if i < mode.len() && mode[i] == b',' {
            i += 1;
            if i == mode.len() {
                sym_bad(out, 0, "operator");
                return None;
            }
        }
    }
    Some((!allowed) & 0o777)
}

const UMASK_HELP: &str = "Usage: umask [-p] [-S] [mode]\nDisplay or set the file mode creation mask.\n\nWith no MODE, print the current mask in octal (four digits).\n  -p        print in a form reusable as shell input (`umask 0022`)\n  -S        print permissions allowed by the mask symbolically\n      --help     display this help and exit\n      --version  output version information and exit\n\nMODE may be an octal number (e.g. 022, 077, 7777) or a symbolic mode\nlike `u=rwx,g=rx,o=` / `go-rwx`, applied to the permissions allowed by\nthe mask.  NovusFS has a flat permission model; the mask is retained as\nshell state for scripts rather than enforced by the VFS.\n";

pub(super) fn cmd_umask(
    shell: &mut Shell,
    cmd: &Cmd,
    _stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    let mut symbolic = false;
    let mut reusable = false;
    let mut mode_arg: Option<&[u8]> = None;
    let mut opts_done = false;
    let mut i = 1usize;
    while i < cmd.argc {
        let a = cmd.argv[i];
        if !opts_done && a == b"--" {
            opts_done = true;
            i += 1;
            continue;
        }
        if !opts_done && a == b"--help" {
            puts(out, UMASK_HELP);
            return 0;
        }
        if !opts_done && a == b"--version" {
            puts(out, "umask (Novus OS nsh) 1.0\n");
            return 0;
        }
        if !opts_done && a.len() > 1 && a[0] == b'-' && a != b"-" {
            if a.len() > 2 && a[1] == b'-' {
                puts(out, "umask: ");
                out.write(a);
                puts(out, ": invalid option\n");
                puts(out, "umask: usage: ");
                puts(out, UMASK_USAGE);
                puts(out, "\n");
                return 2;
            }
            let mut j = 1usize;
            while j < a.len() {
                match a[j] {
                    b'S' => symbolic = true,
                    b'p' => reusable = true,
                    ch => {
                        puts(out, "umask: -");
                        out.write(&[ch]);
                        puts(out, ": invalid option\n");
                        puts(out, "umask: usage: ");
                        puts(out, UMASK_USAGE);
                        puts(out, "\n");
                        return 2;
                    }
                }
                j += 1;
            }
            i += 1;
            continue;
        }
        if mode_arg.is_some() {
            puts(out, "umask: too many arguments\n");
            puts(out, "umask: usage: ");
            puts(out, UMASK_USAGE);
            puts(out, "\n");
            return 2;
        }
        mode_arg = Some(a);
        i += 1;
    }
    if let Some(mode) = mode_arg {
        /* Guard the empty operand before indexing mode[0]: `umask ''` used
         * to panic instead of letting apply_symbolic report the invalid
         * (empty) symbolic mode. */
        if !mode.is_empty() && mode[0] >= b'0' && mode[0] <= b'9' {
            match parse_octal(mode) {
                Some(m) => shell.umask = m,
                None => {
                    puts(out, "umask: ");
                    out.write(mode);
                    puts(out, ": octal number out of range\n");
                    return 1;
                }
            }
        } else {
            match apply_symbolic(shell.umask, mode, out) {
                Some(m) => shell.umask = m,
                None => return 1,
            }
        }
        /* With -S a successful assignment also prints the new symbolic
         * allowed set (bash: `umask -S 022` prints `u=rwx,g=rx,o=rx`); plain
         * `umask 022` and `umask -p 022` stay silent. */
        if symbolic {
            print_mask(out, shell.umask, true, false);
        }
        return 0;
    }
    print_mask(out, shell.umask, symbolic, reusable);
    0
}
