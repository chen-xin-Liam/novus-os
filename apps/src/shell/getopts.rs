//! `getopts`: POSIX option parser for shell scripts.
//!
//! Synopsis: `getopts optstring name [arg ...]`.  Each call consumes the next
//! short option from the arguments (positional parameters when no `arg ...` is
//! given), stores the option letter in `name`, the option argument in
//! `OPTARG`, and the next argument index in `OPTIND`.  A leading `:` in
//! `optstring` selects silent error reporting (`name` becomes `:`, `OPTARG`
//! receives the offending option letter); otherwise diagnostics are printed and
//! `name` becomes `?`.  Calling `getopts` again after resetting `OPTIND` (for
//! example to 1) starts a fresh scan.
//!
//! Supported grammar: clustered options (`-abc`), attached or separate option
//! arguments (`-bVAL`, `-b VAL`), `--` as the end-of-options marker, and
//! stopping at the first non-option operand.  `+` long options are not
//! implemented.

use super::{Cmd, Shell, Sink, Stdin};

fn puts(out: &mut dyn Sink, s: &str) {
    out.write(s.as_bytes());
}

fn putb(out: &mut dyn Sink, b: &[u8]) {
    out.write(b);
}

fn valid_name(name: &[u8]) -> bool {
    if name.is_empty() {
        return false;
    }
    let c0 = name[0];
    if !(c0.is_ascii_alphabetic() || c0 == b'_') {
        return false;
    }
    let mut i = 1usize;
    while i < name.len() {
        let c = name[i];
        if !(c.is_ascii_alphanumeric() || c == b'_') {
            return false;
        }
        i += 1;
    }
    true
}

fn parse_dec_u(text: Option<&[u8]>) -> usize {
    let Some(s) = text else { return 1 };
    let mut i = 0usize;
    while i < s.len() && (s[i] == b' ' || s[i] == b'\t') {
        i += 1;
    }
    let mut v = 0usize;
    let mut any = false;
    while i < s.len() && s[i].is_ascii_digit() {
        any = true;
        v = v.saturating_mul(10).saturating_add((s[i] - b'0') as usize);
        i += 1;
    }
    if !any || v == 0 { 1 } else { v }
}

fn write_dec(buf: &mut [u8; 24], mut v: usize) -> usize {
    let mut tmp = [0u8; 24];
    let mut n = 0usize;
    loop {
        tmp[n] = b'0' + (v % 10) as u8;
        n += 1;
        v /= 10;
        if v == 0 {
            break;
        }
    }
    let mut k = 0usize;
    while k < n {
        buf[k] = tmp[n - 1 - k];
        k += 1;
    }
    n
}

fn set_ind(shell: &mut Shell, ind: usize) {
    let mut buf = [0u8; 24];
    let n = write_dec(&mut buf, ind);
    shell.set_var(b"OPTIND", &buf[..n]);
    shell.getopts_ind = ind;
    shell.getopts_off = 0;
}

/* Copy an argument into a fixed local buffer, returning the original length
 * and the number of bytes copied. */
fn copy_arg(
    shell: &Shell,
    cmd: &Cmd,
    explicit: bool,
    idx: usize,
    dst: &mut [u8; 256],
) -> Option<(usize, usize)> {
    let src: &[u8] = if explicit {
        if idx == 0 || idx > cmd.argc - 3 {
            return None;
        }
        cmd.argv[3 + idx - 1]
    } else {
        shell.positional(idx)?
    };
    let n = src.len().min(dst.len());
    dst[..n].copy_from_slice(&src[..n]);
    Some((src.len(), n))
}

fn finish_end(shell: &mut Shell, name: &[u8], ind: usize, off: usize) -> i32 {
    shell.del_var(b"OPTARG");
    shell.set_var(name, b"?");
    let mut buf = [0u8; 24];
    let n = write_dec(&mut buf, ind);
    shell.set_var(b"OPTIND", &buf[..n]);
    shell.getopts_ind = ind;
    shell.getopts_off = off;
    1
}

pub(super) fn cmd_getopts(
    shell: &mut Shell,
    cmd: &Cmd,
    _stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    if cmd.argc >= 2 {
        let a = cmd.argv[1];
        if a == b"--" {
            puts(out, "getopts: usage: getopts optstring name [arg ...]\n");
            return 2;
        }
        if a.len() > 1 && a[0] == b'-' && a != b"-" {
            puts(out, "getopts: ");
            putb(out, a);
            puts(out, ": invalid option\n");
            puts(out, "getopts: usage: getopts optstring name [arg ...]\n");
            return 2;
        }
    }
    if cmd.argc < 3 {
        puts(out, "getopts: usage: getopts optstring name [arg ...]\n");
        return 2;
    }
    let optstr = cmd.argv[1];
    let name = cmd.argv[2];
    if !valid_name(name) {
        puts(out, "getopts: ");
        putb(out, name);
        puts(out, ": not a valid identifier\n");
        return 1;
    }
    if name.len() > 16 {
        puts(out, "getopts: ");
        putb(out, name);
        puts(out, ": name too long (max 16 bytes)\n");
        return 1;
    }
    let explicit = cmd.argc > 3;
    let nargs = if explicit { cmd.argc - 3 } else { shell.positional_count() };
    let silent = !optstr.is_empty() && optstr[0] == b':';

    let mut ind = parse_dec_u(shell.get_var(b"OPTIND"));
    let mut off = if shell.getopts_ind == ind { shell.getopts_off } else { 0 };
    let mut cur = [0u8; 256];

    loop {
        if ind > nargs {
            return finish_end(shell, name, ind, 0);
        }
        let Some((slen, clen)) = copy_arg(shell, cmd, explicit, ind, &mut cur) else {
            return finish_end(shell, name, ind, 0);
        };
        if off == 0 {
            if slen == 0 {
                return finish_end(shell, name, ind, 0);
            }
            if slen == 2 && clen >= 2 && cur[0] == b'-' && cur[1] == b'-' {
                return finish_end(shell, name, ind + 1, 0);
            }
            if slen < 2 || clen < 2 || cur[0] != b'-' {
                return finish_end(shell, name, ind, 0);
            }
            off = 1;
        }
        if off >= slen {
            ind += 1;
            off = 0;
            continue;
        }
        if off >= clen {
            /* Arguments longer than the local copy can only be option
             * strings; the tail cannot hold an option we can inspect. */
            ind += 1;
            off = 0;
            continue;
        }
        let ch = cur[off];
        off += 1;

        let mut found = false;
        let mut req_arg = false;
        let mut oi = if silent { 1 } else { 0 };
        while oi < optstr.len() {
            if optstr[oi] == ch {
                found = true;
                if oi + 1 < optstr.len() && optstr[oi + 1] == b':' {
                    req_arg = true;
                }
                break;
            }
            oi += 1;
        }

        if found && req_arg {
            if off < slen {
                let mut optarg = [0u8; 64];
                let rest = (slen - off).min(64).min(clen.saturating_sub(off));
                optarg[..rest].copy_from_slice(&cur[off..off + rest]);
                ind += 1;
                shell.set_var(b"OPTARG", &optarg[..rest]);
                shell.set_var(name, &[ch]);
                set_ind(shell, ind);
                return 0;
            }
            if ind < nargs {
                let mut nxt = [0u8; 256];
                let mut optarg = [0u8; 64];
                let mut oalen = 0usize;
                if let Some((nlen, nclen)) = copy_arg(shell, cmd, explicit, ind + 1, &mut nxt) {
                    oalen = nlen.min(64).min(nclen);
                    optarg[..oalen].copy_from_slice(&nxt[..oalen]);
                }
                ind += 2;
                shell.set_var(b"OPTARG", &optarg[..oalen]);
                shell.set_var(name, &[ch]);
                set_ind(shell, ind);
                return 0;
            }
            /* Missing option argument. */
            ind += 1;
            if silent {
                shell.set_var(b"OPTARG", &[ch]);
                shell.set_var(name, b":");
            } else {
                shell.del_var(b"OPTARG");
                puts(out, "getopts: option requires an argument -- ");
                out.write(&[ch]);
                puts(out, "\n");
                shell.set_var(name, b"?");
            }
            set_ind(shell, ind);
            return 0;
        }

        if found {
            if off >= slen {
                ind += 1;
                off = 0;
            }
            shell.del_var(b"OPTARG");
            shell.set_var(name, &[ch]);
            let mut buf = [0u8; 24];
            let n = write_dec(&mut buf, ind);
            shell.set_var(b"OPTIND", &buf[..n]);
            shell.getopts_ind = ind;
            shell.getopts_off = off;
            return 0;
        }

        /* Unknown option letter. */
        if off >= slen {
            ind += 1;
            off = 0;
        }
        if silent {
            shell.set_var(b"OPTARG", &[ch]);
            shell.set_var(name, b"?");
        } else {
            shell.del_var(b"OPTARG");
            puts(out, "getopts: illegal option -- ");
            out.write(&[ch]);
            puts(out, "\n");
            shell.set_var(name, b"?");
        }
        let mut buf = [0u8; 24];
        let n = write_dec(&mut buf, ind);
        shell.set_var(b"OPTIND", &buf[..n]);
        shell.getopts_ind = ind;
        shell.getopts_off = off;
        return 0;
    }
}
