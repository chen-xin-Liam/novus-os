//! `tty`: print the terminal name connected to standard input.
//!
//! Novus nsh has a single interactive terminal (the built-in console).  A
//! sink backed by that terminal reports `is_tty() == true`; pipelines,
//! command substitutions and redirected files use non-tty sinks.  This
//! builtin follows GNU coreutils `tty` option handling and exits 1 with
//! "not a tty" when standard input is not a terminal.

use super::{Cmd, Sink, Shell, Stdin};

const TTY_HELP: &[u8] = br#"Usage: tty [OPTION]...
Print the file name of the terminal connected to standard input.

  -s, --silent, --quiet   print nothing, only return an exit status
      --help     display this help and exit
      --version  output version information and exit

GNU coreutils online help: <https://www.gnu.org/software/coreutils/>
Report any translation bugs to <https://translationproject.org/team/>
Full documentation <https://www.gnu.org/software/coreutils/tty>
or available locally via: info '(coreutils) tty invocation'
"#;
const TTY_VERSION: &[u8] = b"tty (Novus OS nsh) 1.0\n";
const TTY_TRY: &[u8] = b"Try 'tty --help' for more information.\n";
const LONG_OPTS: [(&[u8], u8); 4] = [
    (b"silent", 1),
    (b"quiet", 1),
    (b"help", 2),
    (b"version", 3),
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

fn print_ambig(out: &mut dyn Sink, tok: &[u8], key: &[u8]) {
    puts(out, "tty: option '");
    putb(out, tok);
    puts(out, "' is ambiguous; possibilities:");
    let mut seen = [0u8; 4];
    let mut nseen = 0usize;
    for &(name, id) in LONG_OPTS.iter() {
        if !name.starts_with(key) {
            continue;
        }
        let mut dup = false;
        let mut q = 0usize;
        while q < nseen {
            if seen[q] == id {
                dup = true;
            }
            q += 1;
        }
        if !dup {
            seen[nseen] = id;
            nseen += 1;
            puts(out, " '--");
            putb(out, name);
            puts(out, "'");
        }
    }
    puts(out, "\n");
    out.write(TTY_TRY);
}

pub(super) fn cmd_tty(
    _shell: &mut Shell,
    cmd: &Cmd,
    _stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    let mut silent = false;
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
            let eq_at = body.iter().position(|&c| c == b'=');
            let key: &[u8] = match eq_at {
                Some(q) => &body[..q],
                None => body,
            };
            let (found, count) = resolve_long(key);
            if count == 0 {
                puts(out, "tty: unrecognized option '");
                putb(out, a);
                puts(out, "'\n");
                out.write(TTY_TRY);
                return 2;
            }
            if count > 1 {
                print_ambig(out, a, key);
                return 2;
            }
            let (canon, id) = found.unwrap();
            if eq_at.is_some() {
                puts(out, "tty: option '--");
                putb(out, canon);
                puts(out, "' doesn't allow an argument\n");
                out.write(TTY_TRY);
                return 2;
            }
            if id == 1 {
                silent = true;
            } else if id == 2 {
                out.write(TTY_HELP);
                return 0;
            } else {
                out.write(TTY_VERSION);
                return 0;
            }
            i += 1;
            continue;
        }
        if !only_operands && a.len() > 1 && a[0] == b'-' && a != b"-" {
            let mut q = 1usize;
            while q < a.len() {
                match a[q] {
                    b's' => silent = true,
                    ch => {
                        puts(out, "tty: invalid option -- '");
                        out.write(&[ch]);
                        puts(out, "'\n");
                        out.write(TTY_TRY);
                        return 2;
                    }
                }
                q += 1;
            }
            i += 1;
            continue;
        }
        if operand.is_none() {
            operand = Some(a);
        }
        i += 1;
    }
    if let Some(op) = operand {
        puts(out, "tty: extra operand '");
        putb(out, op);
        puts(out, "'\n");
        out.write(TTY_TRY);
        return 2;
    }
    let is_tty = out.is_tty();
    if !silent {
        if is_tty {
            puts(out, "/dev/console\n");
        } else {
            puts(out, "not a tty\n");
        }
    }
    if is_tty { 0 } else { 1 }
}
