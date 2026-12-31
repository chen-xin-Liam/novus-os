//! `nproc`: print the number of processing units available.
//!
//! Novus OS runs user processes on one installed processor, so `--all`
//! reports 1.  The default count honours the OpenMP tuning variables
//! `OMP_NUM_THREADS` and `OMP_THREAD_LIMIT` the same way GNU coreutils
//! `nproc` does, and `--ignore=N` subtracts the last requested count.

use super::{Cmd, Shell, Sink, Stdin};

const NPROC_HELP: &str = concat!(
    "Usage: nproc [OPTION]...\n",
    "Print the number of processing units available to the current process,\n",
    "which may be less than the number of online processors\n",
    "\n",
    "      --all      print the number of installed processors\n",
    "      --ignore=N  if possible, exclude N processing units\n",
    "      --help     display this help and exit\n",
    "      --version  output version information and exit\n",
    "\n",
    "GNU coreutils online help: <https://www.gnu.org/software/coreutils/>\n",
    "Report any translation bugs to <https://translationproject.org/team/>\n",
    "Full documentation <https://www.gnu.org/software/coreutils/nproc>\n",
    "or available locally via: info '(coreutils) nproc invocation'\n",
);

const INSTALLED_CPUS: u64 = 1;

fn puts(out: &mut dyn Sink, s: &str) {
    out.write(s.as_bytes());
}

fn putb(out: &mut dyn Sink, b: &[u8]) {
    out.write(b);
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

fn try_help(out: &mut dyn Sink) {
    puts(out, "Try 'nproc --help' for more information.\n");
}

fn put_u64(out: &mut dyn Sink, mut v: u64) {
    if v == 0 {
        out.write(b"0");
        return;
    }
    let mut buf = [0u8; 20];
    let mut i = buf.len();
    while v > 0 {
        i -= 1;
        buf[i] = b'0' + (v % 10) as u8;
        v /= 10;
    }
    out.write(&buf[i..]);
}

/* Parse the decimal count accepted by --ignore.  GNU xstrtoumax accepts a
 * plain unsigned decimal only here; leading '+'/'-' and suffixes are invalid. */
fn parse_ignore(val: &[u8]) -> Result<u64, &'static str> {
    if val.is_empty() {
        return Err("invalid");
    }
    let mut v = 0u64;
    let mut i = 0usize;
    while i < val.len() {
        let c = val[i];
        if c < b'0' || c > b'9' {
            return Err("invalid");
        }
        match v.checked_mul(10).and_then(|x| x.checked_add((c - b'0') as u64)) {
            Some(x) => v = x,
            None => return Err("overflow"),
        }
        i += 1;
    }
    Ok(v)
}

/* OMP_* variables are trimmed and parsed like nproc's strtoul loop: values
 * that are not purely decimal, or are 0, are silently ignored. */
fn parse_omp(val: &[u8]) -> Option<Result<u64, ()>> {
    let mut a = 0usize;
    let mut b = val.len();
    while a < b && (val[a] == b' ' || val[a] == b'\t' || val[a] == b'\n'
        || val[a] == b'\r' || val[a] == 0x0b || val[a] == 0x0c)
    {
        a += 1;
    }
    while b > a && (val[b - 1] == b' ' || val[b - 1] == b'\t' || val[b - 1] == b'\n'
        || val[b - 1] == b'\r' || val[b - 1] == 0x0b || val[b - 1] == 0x0c)
    {
        b -= 1;
    }
    if a >= b {
        return None;
    }
    let mut v = 0u64;
    let mut i = a;
    while i < b {
        let c = val[i];
        if c < b'0' || c > b'9' {
            return None;
        }
        v = match v.checked_mul(10).and_then(|x| x.checked_add((c - b'0') as u64)) {
            Some(x) => x,
            None => return Some(Err(())),
        };
        i += 1;
    }
    if v == 0 {
        None
    } else {
        Some(Ok(v))
    }
}

#[derive(PartialEq)]
enum LongArg {
    No,
    Required,
}

struct LongOpt {
    name: &'static [u8],
    arg: LongArg,
}

const LONG_OPTS: [LongOpt; 4] = [
    LongOpt { name: b"all", arg: LongArg::No },
    LongOpt { name: b"ignore", arg: LongArg::Required },
    LongOpt { name: b"help", arg: LongArg::No },
    LongOpt { name: b"version", arg: LongArg::No },
];

fn resolve_long(name: &[u8]) -> Option<usize> {
    let mut exact: Option<usize> = None;
    let mut found: Option<usize> = None;
    let mut count = 0usize;
    for idx in 0..LONG_OPTS.len() {
        let m = LONG_OPTS[idx].name;
        if name.len() <= m.len() && &m[..name.len()] == name {
            count += 1;
            if name.len() == m.len() {
                exact = Some(idx);
            } else if found.is_none() {
                found = Some(idx);
            }
        }
    }
    if exact.is_some() {
        return exact;
    }
    if count == 1 { found } else { None }
}

fn long_is_ambiguous(name: &[u8]) -> bool {
    let mut exact = false;
    let mut count = 0usize;
    for idx in 0..LONG_OPTS.len() {
        let m = LONG_OPTS[idx].name;
        if name.len() <= m.len() && &m[..name.len()] == name {
            count += 1;
            if name.len() == m.len() {
                exact = true;
            }
        }
    }
    !exact && count > 1
}

fn invalid_number(out: &mut dyn Sink, val: &[u8], overflow: bool) {
    puts(out, "nproc: invalid number: ");
    put_sq(out, val);
    if overflow {
        puts(out, ": Value too large for defined data type");
    }
    out.write(b"\n");
}

pub(super) fn cmd_nproc(
    shell: &mut Shell,
    cmd: &Cmd,
    _stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    let mut all = false;
    let mut ignore: u64 = 0;
    let mut first_operand: Option<&[u8]> = None;
    let mut only = false;
    let mut i = 1usize;
    while i < cmd.argc {
        let a = cmd.argv[i];
        if !only && a == b"--" {
            only = true;
            i += 1;
            continue;
        }
        if !only && a.len() >= 2 && a[0] == b'-' && a[1] == b'-' {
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
            let eq_val = eq_at.map(|e| &body[e + 1..]);
            if long_is_ambiguous(name) {
                puts(out, "nproc: option '");
                putb(out, a);
                puts(out, "' is ambiguous; possibilities:");
                let mut t = 0usize;
                while t < LONG_OPTS.len() {
                    let m = LONG_OPTS[t].name;
                    if name.len() <= m.len() && &m[..name.len()] == name {
                        puts(out, " '--");
                        putb(out, m);
                        puts(out, "'");
                    }
                    t += 1;
                }
                out.write(b"\n");
                try_help(out);
                return 1;
            }
            let which = match resolve_long(name) {
                Some(w) => w,
                None => {
                    puts(out, "nproc: unrecognized option '");
                    putb(out, a);
                    puts(out, "'\n");
                    try_help(out);
                    return 1;
                }
            };
            if LONG_OPTS[which].arg == LongArg::No && eq_at.is_some() {
                puts(out, "nproc: option '--");
                putb(out, LONG_OPTS[which].name);
                puts(out, "' doesn't allow an argument\n");
                try_help(out);
                return 1;
            }
            if which == 0 {
                all = true;
            } else if which == 2 {
                puts(out, NPROC_HELP);
                return 0;
            } else if which == 3 {
                puts(out, "nproc (Novus OS nsh) 1.0\n");
                return 0;
            } else {
                let val: &[u8] = if let Some(v) = eq_val {
                    v
                } else if i + 1 < cmd.argc {
                    i += 1;
                    cmd.argv[i]
                } else {
                    puts(out, "nproc: option '--ignore' requires an argument\n");
                    try_help(out);
                    return 1;
                };
                match parse_ignore(val) {
                    Ok(v) => ignore = v,
                    Err(e) => {
                        invalid_number(out, val, e == "overflow");
                        return 1;
                    }
                }
            }
            i += 1;
            continue;
        }
        if !only && a.len() > 1 && a[0] == b'-' {
            puts(out, "nproc: invalid option -- '");
            out.write(&[a[1]]);
            puts(out, "'\n");
            try_help(out);
            return 1;
        }
        if first_operand.is_none() {
            first_operand = Some(a);
        }
        i += 1;
    }
    if let Some(op) = first_operand {
        puts(out, "nproc: extra operand ");
        put_sq(out, op);
        puts(out, "\n");
        try_help(out);
        return 1;
    }

    let mut cpus = INSTALLED_CPUS;
    if !all {
        if let Some(v) = shell.get_var(b"OMP_NUM_THREADS") {
            if let Some(r) = parse_omp(v) {
                cpus = match r {
                    Ok(n) => n,
                    Err(()) => u64::MAX,
                };
            }
        }
        if let Some(v) = shell.get_var(b"OMP_THREAD_LIMIT") {
            if let Some(Ok(n)) = parse_omp(v) {
                if n < cpus {
                    cpus = n;
                }
            }
        }
    }
    if ignore >= cpus {
        cpus = 1;
    } else {
        cpus -= ignore;
        if cpus == 0 {
            cpus = 1;
        }
    }
    put_u64(out, cpus);
    out.write(b"\n");
    0
}
