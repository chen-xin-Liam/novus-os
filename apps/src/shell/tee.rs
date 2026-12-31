//! `tee`: copy standard input to standard output and to files.
//!
//! nsh could redirect a command's output to one file (`> f`) or into one pipe
//! (`| next`), but not both at once. `cmd | tee log` and `cmd | tee a b` failed
//! with "tee: command not found". This builtin copies the input in 4 KiB
//! chunks (fs::IO_MAX) to stdout and to every named file, opening all files
//! first so a bad operand is reported once and the other operands still get
//! their copy. `-a` appends instead of truncating.

use super::{to_str, Cmd, Sink, Shell, Stdin, MAX_ARGS, PATH_MAX};
use crate::fs;

const TEE_TRY: &[u8] = b"Try 'tee --help' for more information.\n";
const MAX_OUTS: usize = MAX_ARGS;
/* GNU coreutils 8.32 long_options declaration order. */
const LONG_OPTS: [&[u8]; 5] = [
    b"append", b"ignore-interrupts", b"output-error", b"help", b"version",
];

const TEE_HELP: &str = r#"Usage: tee [OPTION]... [FILE]...
Copy standard input to each FILE, and also to standard output.

  -a, --append              append to the given FILEs, do not overwrite
  -i, --ignore-interrupts   ignore interrupt signals
  -p                        diagnose errors writing to non pipes
      --output-error[=MODE]   set behavior on write error.  See MODE below
      --help     display this help and exit
      --version  output version information and exit

MODE determines behavior with write errors on the outputs:
  'warn'         diagnose errors writing to any output
  'warn-nopipe'  diagnose errors writing to any output not a pipe
  'exit'         exit on error writing to any output
  'exit-nopipe'  exit on error writing to any output not a pipe
The default MODE for the -p option is 'warn-nopipe'.
The default operation when --output-error is not specified, is to
exit immediately on error writing to a pipe, and diagnose errors
writing to non pipe outputs.

GNU coreutils online help: <https://www.gnu.org/software/coreutils/>
Report any translation bugs to <https://translationproject.org/team/>
Full documentation <https://www.gnu.org/software/coreutils/tee>
or available locally via: info '(coreutils) tee invocation'
"#;

/* GNU tee's `--output-error[=MODE]` accepts four modes and unique prefixes.
 * Return Ok(true) for an exit-on-error mode and Ok(false) for warn modes.
 * nsh has no SIGPIPE delivery policy, so *-nopipe behaves like its base
 * mode for pipe outputs, while exit modes still abort on non-pipe errors. */
fn check_output_mode(v: &[u8], out: &mut dyn Sink) -> Result<bool, ()> {
    const MODES: [&[u8]; 4] = [b"warn", b"warn-nopipe", b"exit", b"exit-nopipe"];
    let mut exact: Option<usize> = None;
    let mut matcher: Option<usize> = None;
    let mut matches = 0usize;
    let mut k = 0usize;
    while k < MODES.len() {
        let m = MODES[k];
        if v == m {
            exact = Some(k);
            break;
        }
        if v.len() <= m.len() && &m[..v.len()] == v {
            matcher = Some(k);
            matches += 1;
        }
        k += 1;
    }
    let which = match exact {
        Some(k) => Some(k),
        None if matches == 1 => matcher,
        None if matches > 1 => {
            puts(out, "tee: ambiguous argument ");
            super::cut::quote_to(out, v);
            puts(out, " for '--output-error'\nValid arguments are:\n  - 'warn'\n  - 'warn-nopipe'\n  - 'exit'\n  - 'exit-nopipe'\n");
            out.write(TEE_TRY);
            return Err(());
        }
        None => {
            puts(out, "tee: invalid argument ");
            super::cut::quote_to(out, v);
            puts(out, " for '--output-error'\nValid arguments are:\n  - 'warn'\n  - 'warn-nopipe'\n  - 'exit'\n  - 'exit-nopipe'\n");
            out.write(TEE_TRY);
            return Err(());
        }
    };
    Ok(matches!(which, Some(2) | Some(3)))
}

fn put_help(out: &mut dyn Sink) {
    puts(out, TEE_HELP);
}
const CHUNK: usize = 4096;

fn puts(out: &mut dyn Sink, s: &str) {
    out.write(s.as_bytes());
}

fn putb(out: &mut dyn Sink, b: &[u8]) {
    out.write(b);
}

/* Per-operand output state. A failed open or a failed write deactivates only
 * that file; stdout and the remaining files keep receiving the stream. */
struct OutFile {
    fd: Option<u64>,
    path: [u8; PATH_MAX],
    plen: usize,
}

impl OutFile {
    fn new() -> OutFile {
        OutFile { fd: None, path: [0u8; PATH_MAX], plen: 0 }
    }

    fn close(&mut self) {
        if let Some(fd) = self.fd.take() {
            fs::close(fd);
        }
    }
}

fn diagnostic(out: &mut dyn Sink, name: &[u8], msg: &str) {
    puts(out, "tee: ");
    super::cut::put_filename(out, name);
    puts(out, ": ");
    puts(out, msg);
    puts(out, "\n");
}

fn open_parent_error(ap: &str) -> &'static str {
    let b = ap.as_bytes();
    let mut slash = b.len();
    while slash > 0 && b[slash - 1] != b'/' {
        slash -= 1;
    }
    let par = if slash <= 1 { "/" } else { &ap[..slash - 1] };
    match fs::stat(par) {
        Some(st) if st.mode == fs::MODE_DIR => "Permission denied",
        Some(_) => "Not a directory",
        None => "No such file or directory",
    }
}

/* Open every operand before reading the first byte, like GNU tee. If one
 * operand cannot be opened the diagnostic names it with GNU quotef() rules;
 * the others are still usable and the command ends with status 1. */
fn tee_open(shell: &mut Shell, arg: &[u8], append: bool, out: &mut dyn Sink,
            slot: &mut OutFile) -> bool {
    if arg.is_empty() {
        diagnostic(out, arg, "No such file or directory");
        return false;
    }
    let mut abs = [0u8; PATH_MAX];
    let n = shell.abs_path(arg, &mut abs);
    if n == 0 {
        diagnostic(out, arg, "No such file or directory");
        return false;
    }
    let ap = to_str(&abs[..n]);
    match fs::stat(ap) {
        Some(st) if st.mode == fs::MODE_DIR => {
            diagnostic(out, arg, "Is a directory");
            return false;
        }
        None => {
            /* Missing is expected for the usual create case; openat decides. */
        }
        Some(_) => {}
    }
    let mut flags = fs::O_WRONLY | fs::O_CREAT;
    if append {
        flags |= fs::O_APPEND;
    } else {
        flags |= fs::O_TRUNC;
    }
    let fd = match fs::openat(fs::AT_FDCWD, ap, flags) {
        Ok(fd) => fd,
        Err(_) => {
            diagnostic(out, arg, open_parent_error(ap));
            return false;
        }
    };
    if arg.len() <= slot.path.len() {
        slot.path[..arg.len()].copy_from_slice(arg);
        slot.plen = arg.len();
    }
    slot.fd = Some(fd);
    true
}

pub(super) fn cmd_tee(
    shell: &mut Shell,
    cmd: &Cmd,
    stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    let mut append = false;
    let mut exit_on_error = false;
    let mut files: [&[u8]; MAX_OUTS] = [b""; MAX_OUTS];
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
        if !only_operands && a.len() > 2 && a[0] == b'-' && a[1] == b'-' {
            let body = &a[2..];
            let mut eq_at = None;
            let mut k = 0usize;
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
            let mut hits: [&'static [u8]; 5] = [b""; 5];
            let mut nhits = 0usize;
            for cand in LONG_OPTS.iter() {
                if cand.starts_with(name) {
                    hits[nhits] = cand;
                    nhits += 1;
                }
            }
            if nhits != 1 {
                if nhits > 1 {
                    puts(out, "tee: option '");
                    putb(out, a);
                    puts(out, "' is ambiguous; possibilities:");
                    let mut k = 0usize;
                    while k < nhits {
                        puts(out, " '--");
                        putb(out, hits[k]);
                        puts(out, "'");
                        k += 1;
                    }
                    puts(out, "\n");
                } else {
                    puts(out, "tee: unrecognized option '");
                    putb(out, a);
                    puts(out, "'\n");
                }
                out.write(TEE_TRY);
                return 1;
            }
            let canon = hits[0];
            if canon == b"help" {
                if eq.is_some() {
                    puts(out, "tee: option '--help' doesn't allow an argument\n");
                    out.write(TEE_TRY);
                    return 1;
                }
                put_help(out);
                return 0;
            }
            if canon == b"version" {
                if eq.is_some() {
                    puts(out, "tee: option '--version' doesn't allow an argument\n");
                    out.write(TEE_TRY);
                    return 1;
                }
                puts(out, "tee (Novus OS nsh) 1.0\n");
                return 0;
            }
            if canon == b"append" || canon == b"ignore-interrupts" {
                if eq.is_some() {
                    puts(out, "tee: option '--");
                    putb(out, canon);
                    puts(out, "' doesn't allow an argument\n");
                    out.write(TEE_TRY);
                    return 1;
                }
                if canon == b"append" {
                    append = true;
                }
            } else {
                match eq {
                    Some(v) => match check_output_mode(v, out) {
                        Ok(e) => exit_on_error = e,
                        Err(()) => return 1,
                    },
                    None => exit_on_error = false,
                }
            }
            i += 1;
            continue;
        }
        if !only_operands && a.len() >= 2 && a[0] == b'-' {
            let mut j = 1usize;
            while j < a.len() {
                match a[j] {
                    b'a' => append = true,
                    b'i' => {}
                    b'p' => exit_on_error = false,
                    ch => {
                        puts(out, "tee: invalid option -- '");
                        out.write(&[ch]);
                        puts(out, "'\n");
                        out.write(TEE_TRY);
                        return 1;
                    }
                }
                j += 1;
            }
            i += 1;
            continue;
        }
        if nfiles >= files.len() {
            puts(out, "tee: too many files\n");
            return 1;
        }
        files[nfiles] = a;
        nfiles += 1;
        i += 1;
    }

    let mut slots: [OutFile; MAX_OUTS] = core::array::from_fn(|_| OutFile::new());
    let mut status = 0;
    let mut k = 0usize;
    while k < nfiles {
        if !tee_open(shell, files[k], append, out, &mut slots[k]) {
            status = 1;
            if exit_on_error {
                let mut c = 0usize;
                while c < k {
                    slots[c].close();
                    c += 1;
                }
                return 1;
            }
        }
        k += 1;
    }

    let mut buf = [0u8; CHUNK];
    loop {
        let n = stdin.read(&mut buf);
        if n == 0 {
            break;
        }
        let data = &buf[..n];
        out.write(data);
        let mut w = 0usize;
        while w < nfiles {
            if let Some(fd) = slots[w].fd {
                if !fs::write_all(fd, data) {
                    diagnostic(out, &slots[w].path[..slots[w].plen], "write error");
                    status = 1;
                    slots[w].close();
                    if exit_on_error {
                        let mut c = 0usize;
                        while c < nfiles {
                            slots[c].close();
                            c += 1;
                        }
                        return 1;
                    }
                }
            }
            w += 1;
        }
    }

    let mut k = 0usize;
    while k < nfiles {
        slots[k].close();
        k += 1;
    }
    status
}
