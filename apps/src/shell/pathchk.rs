//! `pathchk`: diagnose invalid or unportable file names.
//!
//! Matches GNU coreutils `pathchk` 8.32 for the observable checks used in
//! nsh: `-p/--portability` POSIX limits (path length 255, component length
//! 14), `-P` empty-name and leading-'-' checks, and the host limits (path
//! length below 4096, component length 255).  No filesystem access is needed
//! and no heap is used.

use super::{Cmd, Sink, Shell, Stdin};

const TRY: &[u8] = b"Try 'pathchk --help' for more information.\n";
const HELP: &[u8] = br#"Usage: pathchk [OPTION]... NAME...
Diagnose invalid or unportable file names.

  -p                  check for most POSIX systems
  -P                  check for empty names and leading "-"
      --portability   check for all POSIX systems (equivalent to -p -P)
      --help     display this help and exit
      --version  output version information and exit

GNU coreutils online help: <https://www.gnu.org/software/coreutils/>
Report any translation bugs to <https://translationproject.org/team/>
Full documentation <https://www.gnu.org/software/coreutils/pathchk>
or available locally via: info '(coreutils) pathchk invocation'
"#;

fn puts(out: &mut dyn Sink, s: &str) {
    out.write(s.as_bytes());
}

fn putb(out: &mut dyn Sink, b: &[u8]) {
    out.write(b);
}

fn put_u64(out: &mut dyn Sink, mut n: u64) {
    let mut b = [0u8; 20];
    let mut i = b.len();
    if n == 0 {
        out.write(b"0");
        return;
    }
    while n > 0 {
        i -= 1;
        b[i] = b'0' + (n % 10) as u8;
        n /= 10;
    }
    out.write(&b[i..]);
}

fn check_one(name: &[u8], portable: bool, check_leading: bool, out: &mut dyn Sink) -> bool {
    if name.is_empty() {
        if portable || check_leading {
            puts(out, "pathchk: empty file name\n");
        } else {
            puts(out, "pathchk: '': No such file or directory\n");
        }
        return false;
    }
    if check_leading {
        let mut k = 0usize;
        while k < name.len() {
            if name[k] == b'-' && (k == 0 || name[k - 1] == b'/') {
                puts(out, "pathchk: leading '-' in a component of file name '");
                putb(out, name);
                puts(out, "'\n");
                return false;
            }
            k += 1;
        }
    }
    let path_limit: usize = if portable { 255 } else { 4095 };
    if name.len() > path_limit {
        if portable {
            puts(out, "pathchk: limit 255 exceeded by length ");
            put_u64(out, name.len() as u64);
            puts(out, " of file name '");
            putb(out, name);
            puts(out, "'\n");
        } else {
            puts(out, "pathchk: ");
            putb(out, name);
            puts(out, ": File name too long\n");
        }
        return false;
    }
    let comp_limit: usize = if portable { 14 } else { 255 };
    let mut start = 0usize;
    let mut k = 0usize;
    while k <= name.len() {
        if k == name.len() || name[k] == b'/' {
            let comp = &name[start..k];
            if comp.len() > comp_limit {
                let has_slash = name.iter().any(|&c| c == b'/');
                let path_style = !portable
                    && (!has_slash || name[0] == b'/' || name.starts_with(b"./"));
                if path_style {
                    puts(out, "pathchk: ");
                    putb(out, name);
                    puts(out, ": File name too long\n");
                } else {
                    puts(out, "pathchk: limit ");
                    put_u64(out, comp_limit as u64);
                    puts(out, " exceeded by length ");
                    put_u64(out, comp.len() as u64);
                    puts(out, " of file name component '");
                    putb(out, comp);
                    puts(out, "'\n");
                }
                return false;
            }
            start = k + 1;
        }
        k += 1;
    }
    true
}

pub(super) fn cmd_pathchk(
    _shell: &mut Shell,
    cmd: &Cmd,
    _stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    let mut portable = false;
    let mut check_leading = false;
    let mut help = false;
    let mut version = false;
    let mut only = false;
    let mut i = 1usize;
    let mut stop_opts = false;
    let mut names: [&[u8]; super::MAX_ARGS] = [b""; super::MAX_ARGS];
    let mut n_names = 0usize;
    while i < cmd.argc {
        let a = cmd.argv[i];
        if !only && !stop_opts && a == b"--" {
            only = true;
            i += 1;
            continue;
        }
        if !only && !stop_opts && a.len() > 2 && a[0] == b'-' && a[1] == b'-' {
            let body = &a[2..];
            let eq_at = body.iter().position(|&c| c == b'=');
            let key: &[u8] = match eq_at {
                Some(q) => &body[..q],
                None => body,
            };
            let matches: [(&[u8], u8); 3] = [
                (b"portability", 1),
                (b"help", 2),
                (b"version", 3),
            ];
            let mut hit: Option<(&[u8], u8)> = None;
            let mut exact: Option<(&[u8], u8)> = None;
            let mut count = 0usize;
            for &(opt, id) in matches.iter() {
                if opt.starts_with(key) {
                    count += 1;
                    if hit.is_none() {
                        hit = Some((opt, id));
                    }
                    if opt.len() == key.len() {
                        exact = Some((opt, id));
                    }
                }
            }
            if count == 0 {
                puts(out, "pathchk: unrecognized option '");
                putb(out, a);
                puts(out, "'\n");
                out.write(TRY);
                return 1;
            }
            if exact.is_none() && count > 1 {
                puts(out, "pathchk: option '");
                putb(out, a);
                puts(out, "' is ambiguous; possibilities:");
                for &(opt, _) in matches.iter() {
                    if opt.starts_with(key) {
                        puts(out, " '--");
                        putb(out, opt);
                        puts(out, "'");
                    }
                }
                puts(out, "\n");
                out.write(TRY);
                return 1;
            }
            let (canon, found) = exact.or(hit).unwrap();
            if eq_at.is_some() {
                puts(out, "pathchk: option '--");
                putb(out, canon);
                puts(out, "' doesn't allow an argument\n");
                out.write(TRY);
                return 1;
            }
            if found == 1 {
                portable = true;
                check_leading = true;
            } else if found == 2 {
                help = true;
            } else {
                version = true;
            }
            i += 1;
            continue;
        }
        if !only && !stop_opts && a.len() > 1 && a[0] == b'-' {
            let mut k = 1usize;
            while k < a.len() {
                match a[k] {
                    b'p' => portable = true,
                    b'P' => check_leading = true,
                    c => {
                        puts(out, "pathchk: invalid option -- '");
                        out.write(&[c]);
                        puts(out, "'\n");
                        out.write(TRY);
                        return 1;
                    }
                }
                k += 1;
            }
            i += 1;
            continue;
        }
        if n_names < names.len() {
            names[n_names] = a;
            n_names += 1;
        }
        stop_opts = true;
        i += 1;
    }
    if help {
        out.write(HELP);
        return 0;
    }
    if version {
        puts(out, "pathchk (Novus OS nsh) 1.0\n");
        return 0;
    }
    if n_names == 0 {
        puts(out, "pathchk: missing operand\n");
        out.write(TRY);
        return 1;
    }
    let mut rc = 0i32;
    let mut k = 0usize;
    while k < n_names {
        if !check_one(names[k], portable, check_leading, out) {
            rc = 1;
        }
        k += 1;
    }
    rc
}