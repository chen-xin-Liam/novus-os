//! `users`: output who is currently logged in.
//!
//! Novus nsh has a single interactive local account (`USER`, normally
//! `user`).  When a FILE operand is supplied no utmp/wtmp parser is
//! available yet, so the command succeeds with no output (the same result
//! GNU `users` produces for a file without user records).  Option parsing,
//! diagnostics and help match GNU coreutils 8.32.

use super::{Cmd, Sink, Shell, Stdin};

const USERS_HELP: &[u8] = br#"Usage: users [OPTION]... [FILE]
Output who is currently logged in according to FILE.
If FILE is not specified, use /var/run/utmp.  /var/log/wtmp as FILE is common.

      --help     display this help and exit
      --version  output version information and exit

GNU coreutils online help: <https://www.gnu.org/software/coreutils/>
Report any translation bugs to <https://translationproject.org/team/>
Full documentation <https://www.gnu.org/software/coreutils/users>
or available locally via: info '(coreutils) users invocation'
"#;
const LONG_OPTS: [(&[u8], u8); 2] = [
    (b"help", 1),
    (b"version", 2),
];

fn puts(out: &mut dyn Sink, s: &str) {
    out.write(s.as_bytes());
}

fn putb(out: &mut dyn Sink, b: &[u8]) {
    out.write(b);
}

fn resolve_long(key: &[u8]) -> (Option<(&'static [u8], u8)>, usize) {
    let mut hit: Option<(&'static [u8], u8)> = None;
    let mut exact: Option<(&'static [u8], u8)> = None;
    let mut count = 0usize;
    for &(name, id) in LONG_OPTS.iter() {
        if name.starts_with(key) {
            count += 1;
            if hit.is_none() {
                hit = Some((name, id));
            }
            if name.len() == key.len() {
                exact = Some((name, id));
            }
        }
    }
    if let Some(e) = exact {
        (Some(e), 1)
    } else {
        (hit, count)
    }
}

pub(super) fn cmd_users(
    shell: &mut Shell,
    cmd: &Cmd,
    _stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    let mut only_operands = false;
    let mut operand: Option<&[u8]> = None;
    let mut extra: Option<&[u8]> = None;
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
            let eq_at = body.iter().position(|&c| c == b'=');
            let key: &[u8] = match eq_at {
                Some(q) => &body[..q],
                None => body,
            };
            let (found, count) = resolve_long(key);
            if count == 0 {
                puts(out, "users: unrecognized option '");
                putb(out, a);
                puts(out, "'\nTry 'users --help' for more information.\n");
                return 1;
            }
            if count > 1 {
                puts(out, "users: option '");
                putb(out, a);
                puts(out, "' is ambiguous; possibilities: '--help' '--version'\n");
                puts(out, "Try 'users --help' for more information.\n");
                return 1;
            }
            let (canon, id) = found.unwrap();
            if eq_at.is_some() {
                puts(out, "users: option '--");
                putb(out, canon);
                puts(out, "' doesn't allow an argument\nTry 'users --help' for more information.\n");
                return 1;
            }
            if id == 1 {
                out.write(USERS_HELP);
            } else {
                puts(out, "users (Novus OS nsh) 1.0\n");
            }
            return 0;
        }
        if !only_operands && a.len() > 1 && a[0] == b'-' && a != b"-" {
            for &ch in &a[1..] {
                puts(out, "users: invalid option -- '");
                out.write(&[ch]);
                puts(out, "'\nTry 'users --help' for more information.\n");
                return 1;
            }
        }
        if operand.is_none() {
            operand = Some(a);
        } else if extra.is_none() {
            extra = Some(a);
        }
        i += 1;
    }
    if let Some(x) = extra {
        puts(out, "users: extra operand '");
        putb(out, x);
        puts(out, "'\nTry 'users --help' for more information.\n");
        return 1;
    }
    if operand.is_some() {
        return 0;
    }
    let name: &[u8] = shell.get_var(b"USER").unwrap_or(b"user");
    out.write(name);
    out.write(b"\n");
    0
}
