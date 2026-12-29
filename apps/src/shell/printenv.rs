//! `printenv`: print environment variable values or all name=value pairs.
//!
//! Matches GNU coreutils `printenv` 8.32: with no operands, print every
//! variable as `name=value`; with operands, print only the requested values
//! and exit 1 if any requested variable is unset.  `-0/--null` terminates
//! each item with NUL instead of newline.  All output is streamed with no
//! heap allocation.

use super::{Cmd, Sink, Shell, Stdin};

const TRY: &[u8] = b"Try 'printenv --help' for more information.\n";
const HELP: &[u8] = br#"Usage: printenv [OPTION]... [VARIABLE]...
Print the values of the specified environment VARIABLE(s).
If no VARIABLE is specified, print name and value pairs for them all.

  -0, --null     end each output line with NUL, not newline
      --help     display this help and exit
      --version  output version information and exit

NOTE: your shell may have its own version of printenv, which usually supersedes
the version described here.  Please refer to your shell's documentation
for details about the options it supports.

GNU coreutils online help: <https://www.gnu.org/software/coreutils/>
Report any translation bugs to <https://translationproject.org/team/>
Full documentation <https://www.gnu.org/software/coreutils/printenv>
or available locally via: info '(coreutils) printenv invocation'
"#;

fn puts(out: &mut dyn Sink, s: &str) {
    out.write(s.as_bytes());
}

fn putb(out: &mut dyn Sink, b: &[u8]) {
    out.write(b);
}

pub(super) fn cmd_printenv(
    shell: &mut Shell,
    cmd: &Cmd,
    _stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    let mut null = false;
    let mut only = false;
    let mut operands: [&[u8]; super::MAX_ARGS] = [b""; super::MAX_ARGS];
    let mut n_ops = 0usize;
    let mut i = 1usize;
    while i < cmd.argc {
        let a = cmd.argv[i];
        if !only && a == b"--" {
            only = true;
            i += 1;
            continue;
        }
        if !only && a.len() > 2 && a[0] == b'-' && a[1] == b'-' {
            let body = &a[2..];
            let eq = body.iter().position(|&c| c == b'=');
            let name: &[u8] = match eq {
                Some(q) => &body[..q],
                None => body,
            };
            let opts: [(&[u8], u8); 3] = [
                (b"null", 1),
                (b"help", 2),
                (b"version", 3),
            ];
            let mut hit: Option<(&[u8], u8)> = None;
            let mut exact: Option<(&[u8], u8)> = None;
            let mut count = 0usize;
            for &(opt, id) in opts.iter() {
                if opt.starts_with(name) {
                    count += 1;
                    if hit.is_none() {
                        hit = Some((opt, id));
                    }
                    if opt.len() == name.len() {
                        exact = Some((opt, id));
                    }
                }
            }
            if count == 0 {
                puts(out, "printenv: unrecognized option '");
                putb(out, a);
                puts(out, "'\n");
                out.write(TRY);
                return 2;
            }
            if exact.is_none() && count > 1 {
                puts(out, "printenv: option '");
                putb(out, a);
                puts(out, "' is ambiguous; possibilities:");
                for &(opt, _) in opts.iter() {
                    if opt.starts_with(name) {
                        puts(out, " '--");
                        putb(out, opt);
                        puts(out, "'");
                    }
                }
                puts(out, "\n");
                out.write(TRY);
                return 2;
            }
            let (canon, found) = exact.or(hit).unwrap();
            if eq.is_some() {
                puts(out, "printenv: option '--");
                putb(out, canon);
                puts(out, "' doesn't allow an argument\n");
                out.write(TRY);
                return 2;
            }
            if found == 1 {
                null = true;
            } else if found == 2 {
                out.write(HELP);
                return 0;
            } else {
                puts(out, "printenv (Novus OS nsh) 1.0\n");
                return 0;
            }
            i += 1;
            continue;
        }
        if !only && a.len() > 1 && a[0] == b'-' {
            let mut k = 1usize;
            while k < a.len() {
                match a[k] {
                    b'0' => null = true,
                    c => {
                        puts(out, "printenv: invalid option -- '");
                        out.write(&[c]);
                        puts(out, "'\n");
                        out.write(TRY);
                        return 2;
                    }
                }
                k += 1;
            }
            i += 1;
            continue;
        }
        if n_ops < operands.len() {
            operands[n_ops] = a;
            n_ops += 1;
        }
        i += 1;
    }
    let sep: &[u8] = if null { b"\0" } else { b"\n" };
    if n_ops == 0 {
        let n = shell.var_count();
        let mut k = 0usize;
        while k < n {
            if let Some((name, val)) = shell.var_at(k) {
                putb(out, name);
                out.write(b"=");
                putb(out, val);
                out.write(sep);
            }
            k += 1;
        }
        return 0;
    }
    let mut rc = 0i32;
    let mut k = 0usize;
    while k < n_ops {
        match shell.get_var(operands[k]) {
            Some(v) => {
                putb(out, v);
                out.write(sep);
            }
            None => rc = 1,
        }
        k += 1;
    }
    rc
}