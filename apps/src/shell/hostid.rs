//! `hostid`: print the numeric identifier (in hexadecimal) for this host.
//!
//! Novus OS has one static node identity ("novus", also reported by
//! `uname -n` and `hostname`).  Its host identifier is the fixed 32-bit
//! constant 0x4e4f5655 (ASCII "NOVU"), printed in the same zero-padded
//! eight-digit lowercase hexadecimal form as GNU hostid.  Option parsing
//! follows GNU getopt_long: long options may be abbreviated, ambiguous
//! prefixes list every candidate, and operands are rejected as extra
//! operands (even when options also appear).

use super::{Cmd, Shell, Sink, Stdin};

const HOSTID_HELP: &[u8] = br#"Usage: hostid [OPTION]
Print the numeric identifier (in hexadecimal) for the current host.

      --help     display this help and exit
      --version  output version information and exit

GNU coreutils online help: <https://www.gnu.org/software/coreutils/>
Report any translation bugs to <https://translationproject.org/team/>
Full documentation <https://www.gnu.org/software/coreutils/hostid>
or available locally via: info '(coreutils) hostid invocation'
"#;
const HOSTID_ID: u32 = 0x4e4f_5655;
const HOSTID_VERSION: &[u8] = b"hostid (Novus OS nsh) 1.0\n";

fn puts(out: &mut dyn Sink, s: &str) {
    out.write(s.as_bytes());
}

fn putb(out: &mut dyn Sink, b: &[u8]) {
    out.write(b);
}

fn try_help(out: &mut dyn Sink) {
    puts(out, "Try 'hostid --help' for more information.\n");
}

fn put_sq(out: &mut dyn Sink, s: &[u8]) {
    puts(out, "'");
    let mut i = 0usize;
    while i < s.len() {
        let c = s[i];
        if c == b'\'' {
            puts(out, "\\'");
        } else {
            out.write(&[c]);
        }
        i += 1;
    }
    puts(out, "'");
}

fn put_hex8(out: &mut dyn Sink, v: u32) {
    let mut buf = [b'0'; 8];
    let mut x = v;
    let mut i = 8usize;
    while i > 0 {
        i -= 1;
        let d = (x & 0xf) as u8;
        buf[i] = if d < 10 { b'0' + d } else { b'a' + (d - 10) };
        x >>= 4;
    }
    out.write(&buf);
}

const LONG_OPTS: [&[u8]; 2] = [b"help", b"version"];

fn resolve_long(name: &[u8]) -> (Option<usize>, usize) {
    let mut exact: Option<usize> = None;
    let mut found: Option<usize> = None;
    let mut count = 0usize;
    let mut k = 0usize;
    while k < LONG_OPTS.len() {
        let m = LONG_OPTS[k];
        if name.len() <= m.len() && &m[..name.len()] == name {
            count += 1;
            if name.len() == m.len() {
                exact = Some(k);
            } else if found.is_none() {
                found = Some(k);
            }
        }
        k += 1;
    }
    if let Some(e) = exact {
        (Some(e), 1)
    } else if count == 1 {
        (found, 1)
    } else {
        (None, count)
    }
}

pub(super) fn cmd_hostid(
    _shell: &mut Shell,
    cmd: &Cmd,
    _stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    let mut only_operands = false;
    let mut operand: Option<&[u8]> = None;
    let mut i = 1usize;
    while i < cmd.argc {
        let a = cmd.argv[i];
        if !only_operands && a == b"--" {
            only_operands = true;
            i += 1;
            continue;
        }
        if !only_operands && a.len() > 2 && a[0] == b'-' && a[1] == b'-' {
            let body = &a[2..];
            let mut eq_at: Option<usize> = None;
            let mut k = 0usize;
            while k < body.len() {
                if body[k] == b'=' {
                    eq_at = Some(k);
                    break;
                }
                k += 1;
            }
            let name = if let Some(e) = eq_at { &body[..e] } else { body };
            let has_val = eq_at.is_some();
            let (resolved, matches) = resolve_long(name);
            let which = match resolved {
                Some(w) => w,
                None => {
                    if matches > 1 {
                        puts(out, "hostid: option '");
                        putb(out, a);
                        puts(out, "' is ambiguous; possibilities:");
                        for &m in LONG_OPTS.iter() {
                            if name.len() <= m.len() && &m[..name.len()] == name {
                                puts(out, " '--");
                                putb(out, m);
                                puts(out, "'");
                            }
                        }
                        puts(out, "\n");
                    } else {
                        puts(out, "hostid: unrecognized option '");
                        putb(out, a);
                        puts(out, "'\n");
                    }
                    try_help(out);
                    return 1;
                }
            };
            if has_val {
                puts(out, "hostid: option '--");
                putb(out, LONG_OPTS[which]);
                puts(out, "' doesn't allow an argument\n");
                try_help(out);
                return 1;
            }
            if which == 0 {
                out.write(HOSTID_HELP);
            } else {
                out.write(HOSTID_VERSION);
            }
            return 0;
        }
        if !only_operands && a.len() > 1 && a[0] == b'-' {
            puts(out, "hostid: invalid option -- '");
            out.write(&[a[1]]);
            puts(out, "'\n");
            try_help(out);
            return 1;
        }
        if operand.is_none() {
            operand = Some(a);
        }
        i += 1;
    }
    if let Some(op) = operand {
        puts(out, "hostid: extra operand ");
        put_sq(out, op);
        puts(out, "\n");
        try_help(out);
        return 1;
    }
    put_hex8(out, HOSTID_ID);
    out.write(b"\n");
    0
}
