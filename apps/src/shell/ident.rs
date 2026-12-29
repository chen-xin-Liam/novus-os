//! Small session identity utilities: `arch`, `logname` and `groups`.
//!
//! Novus OS nsh has one session user ("user", uid/gid 1000, group "user"),
//! the same identity reported by `whoami` and `id`, and one machine
//! architecture (x86_64, matching `uname -m`). These three GNU commands
//! expose those fixed facts with GNU's option scanning, diagnostics and
//! exit statuses. They do not read a utmp/wtmp database, which nsh does not
//! have; `logname` therefore reports the logged-in session name instead of
//! failing with "no login name".

use super::{Cmd, Sink, Shell, Stdin, MAX_ARGS};

const ARCH_HELP: &str = r#"Usage: arch [OPTION]...
Print machine architecture.

      --help     display this help and exit
      --version  output version information and exit

GNU coreutils online help: <https://www.gnu.org/software/coreutils/>
Report any translation bugs to <https://translationproject.org/team/>
Full documentation <https://www.gnu.org/software/coreutils/arch>
or available locally via: info '(coreutils) arch invocation'
"#;
const LOGNAME_HELP: &str = r#"Usage: logname [OPTION]
Print the name of the current user.

      --help     display this help and exit
      --version  output version information and exit

GNU coreutils online help: <https://www.gnu.org/software/coreutils/>
Report any translation bugs to <https://translationproject.org/team/>
Full documentation <https://www.gnu.org/software/coreutils/logname>
or available locally via: info '(coreutils) logname invocation'
"#;
const GROUPS_HELP: &str = r#"Usage: groups [OPTION]... [USERNAME]...
Print group memberships for each USERNAME or, if no USERNAME is specified, for
the current process (which may differ if the groups database has changed).
      --help     display this help and exit
      --version  output version information and exit

GNU coreutils online help: <https://www.gnu.org/software/coreutils/>
Report any translation bugs to <https://translationproject.org/team/>
Full documentation <https://www.gnu.org/software/coreutils/groups>
or available locally via: info '(coreutils) groups invocation'
"#;

const SESSION_USER: &[u8] = b"user";

fn puts(out: &mut dyn Sink, s: &str) {
    out.write(s.as_bytes());
}

fn putb(out: &mut dyn Sink, b: &[u8]) {
    out.write(b);
}

fn try_help(out: &mut dyn Sink, prog: &str) {
    puts(out, "Try '");
    puts(out, prog);
    puts(out, " --help' for more information.\n");
}

/// GNU getopt_long-style scan for the only long options these commands have:
/// --help and --version (unique prefixes accepted, no arguments allowed).
/// Empty prefixes such as `--=` and `--=x` are ambiguous like GNU getopt.
/// Returns Some(exit status) when the option was handled, None otherwise.
fn long_opt(prog: &str, arg: &[u8], help: &str, out: &mut dyn Sink) -> Option<i32> {
    let body = &arg[2..];
    let mut eq: Option<usize> = None;
    let mut q = 0usize;
    while q < body.len() {
        if body[q] == b'=' {
            eq = Some(q);
            break;
        }
        q += 1;
    }
    let key = match eq {
        Some(q) => &body[..q],
        None => body,
    };
    let cands: [&[u8]; 2] = [b"help", b"version"];
    let mut exact: Option<&'static [u8]> = None;
    let mut count = 0usize;
    for cand in cands.iter() {
        if cand.starts_with(key) {
            count += 1;
            if cand.len() == key.len() {
                exact = Some(if *cand == b"help" { b"help" } else { b"version" });
            }
        }
    }
    if count == 0 {
        puts(out, prog);
        puts(out, ": unrecognized option '");
        putb(out, arg);
        puts(out, "'\n");
        try_help(out, prog);
        return Some(1);
    }
    if count > 1 {
        puts(out, prog);
        puts(out, ": option '");
        putb(out, arg);
        puts(out, "' is ambiguous; possibilities: '--help' '--version'\n");
        try_help(out, prog);
        return Some(1);
    }
    let name = exact.unwrap_or(if count == 1 {
        if b"help".starts_with(key) { b"help" } else { b"version" }
    } else { b"help" });
    if eq.is_some() {
        puts(out, prog);
        puts(out, ": option '--");
        putb(out, name);
        puts(out, "' doesn't allow an argument\n");
        try_help(out, prog);
        return Some(1);
    }
    if name == b"help" {
        puts(out, help);
    } else {
        puts(out, prog);
        puts(out, " (Novus OS nsh) 1.0\n");
    }
    Some(0)
}

fn invalid_short(prog: &str, ch: u8, out: &mut dyn Sink) -> i32 {
    puts(out, prog);
    puts(out, ": invalid option -- '");
    out.write(&[ch]);
    puts(out, "'\n");
    try_help(out, prog);
    1
}

pub(super) fn cmd_arch(
    _shell: &mut Shell,
    cmd: &Cmd,
    _stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    let mut operand: Option<&[u8]> = None;
    let mut opts_done = false;
    let mut k = 1usize;
    while k < cmd.argc {
        let a = cmd.argv[k];
        if !opts_done && a == b"--" {
            opts_done = true;
        } else if !opts_done && a.len() > 2 && a[0] == b'-' && a[1] == b'-' {
            if let Some(rc) = long_opt("arch", a, ARCH_HELP, out) {
                return rc;
            }
        } else if !opts_done && a.len() > 1 && a[0] == b'-' {
            return invalid_short("arch", a[1], out);
        } else if operand.is_none() {
            operand = Some(a);
        }
        k += 1;
    }
    if let Some(op) = operand {
        puts(out, "arch: extra operand '");
        putb(out, op);
        puts(out, "'\n");
        try_help(out, "arch");
        return 1;
    }
    puts(out, "x86_64\n");
    0
}

pub(super) fn cmd_logname(
    _shell: &mut Shell,
    cmd: &Cmd,
    _stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    let mut operand: Option<&[u8]> = None;
    let mut opts_done = false;
    let mut k = 1usize;
    while k < cmd.argc {
        let a = cmd.argv[k];
        if !opts_done && a == b"--" {
            opts_done = true;
        } else if !opts_done && a.len() > 2 && a[0] == b'-' && a[1] == b'-' {
            if let Some(rc) = long_opt("logname", a, LOGNAME_HELP, out) {
                return rc;
            }
        } else if !opts_done && a.len() > 1 && a[0] == b'-' {
            return invalid_short("logname", a[1], out);
        } else if operand.is_none() {
            operand = Some(a);
        }
        k += 1;
    }
    if let Some(op) = operand {
        puts(out, "logname: extra operand '");
        putb(out, op);
        puts(out, "'\n");
        try_help(out, "logname");
        return 1;
    }
    putb(out, SESSION_USER);
    out.write(b"\n");
    0
}

pub(super) fn cmd_groups(
    _shell: &mut Shell,
    cmd: &Cmd,
    _stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    let mut ops: [&[u8]; MAX_ARGS] = [b""; MAX_ARGS];
    let mut nops = 0usize;
    let mut opts_done = false;
    let mut k = 1usize;
    while k < cmd.argc {
        let a = cmd.argv[k];
        if !opts_done && a == b"--" {
            opts_done = true;
        } else if !opts_done && a.len() > 2 && a[0] == b'-' && a[1] == b'-' {
            if let Some(rc) = long_opt("groups", a, GROUPS_HELP, out) {
                return rc;
            }
        } else if !opts_done && a.len() > 1 && a[0] == b'-' {
            return invalid_short("groups", a[1], out);
        } else {
            ops[nops] = a;
            nops += 1;
        }
        k += 1;
    }
    if nops == 0 {
        putb(out, SESSION_USER);
        out.write(b"\n");
        return 0;
    }
    let mut rc = 0i32;
    let mut i = 0usize;
    while i < nops {
        let name = ops[i];
        if name == SESSION_USER {
            putb(out, SESSION_USER);
            out.write(b" : ");
            putb(out, SESSION_USER);
            out.write(b"\n");
        } else {
            puts(out, "groups: '");
            putb(out, name);
            puts(out, "': no such user\n");
            rc = 1;
        }
        i += 1;
    }
    rc
}
