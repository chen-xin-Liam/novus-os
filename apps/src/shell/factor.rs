//! `factor`: print the prime factors of non-negative integers.
//!
//! Accepts unsigned 64-bit numbers (0 and 1 print an empty factor list).
//! Primality uses deterministic Miller-Rabin for 64-bit integers and
//! composite splitting uses Brent's Pollard rho with u128 modular multiply,
//! so large primes and semiprimes do not fall back to trial division.

use core::cell::UnsafeCell;
use super::{Cmd, Sink, Shell, Stdin, MAX_ARGS};

const FACTOR_HELP: &str = concat!(
    "Usage: factor [NUMBER]...\n",
    "  or:  factor OPTION\n",
    "Print the prime factors of each specified integer NUMBER.  If none\n",
    "are specified on the command line, read them from standard input.\n",
    "\n",
    "      --help     display this help and exit\n",
    "      --version  output version information and exit\n",
    "\n",
    "GNU coreutils online help: <https://www.gnu.org/software/coreutils/>\n",
    "Report any translation bugs to <https://translationproject.org/team/>\n",
    "Full documentation <https://www.gnu.org/software/coreutils/factor>\n",
    "or available locally via: info '(coreutils) factor invocation'\n",
);

const PENDING_CAP: usize = 4096;

struct Pending {
    vals: [u64; PENDING_CAP],
    n: usize,
}

unsafe impl Sync for Pending {}

struct PendingCell(UnsafeCell<Pending>);

unsafe impl Sync for PendingCell {}

static PENDING: PendingCell = PendingCell(UnsafeCell::new(Pending {
    vals: [0u64; PENDING_CAP],
    n: 0,
}));

fn pend() -> &'static mut Pending {
    unsafe { &mut *PENDING.0.get() }
}

fn puts(out: &mut dyn Sink, s: &str) {
    out.write(s.as_bytes());
}

fn putb(out: &mut dyn Sink, b: &[u8]) {
    out.write(b);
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

fn diag(out: &mut dyn Sink, msg: &str) {
    puts(out, "factor: ");
    puts(out, msg);
    puts(out, "\n");
}

fn invalid(out: &mut dyn Sink, tok: &[u8]) {
    puts(out, "factor: '");
    putb(out, tok);
    puts(out, "' is not a valid positive integer\n");
}

fn try_help(out: &mut dyn Sink) {
    puts(out, "Try 'factor --help' for more information.\n");
}

fn mod_mul(a: u64, b: u64, m: u64) -> u64 {
    ((a as u128 * b as u128) % m as u128) as u64
}

fn mod_pow(mut a: u64, mut e: u64, m: u64) -> u64 {
    let mut r = 1u64 % m;
    a %= m;
    while e > 0 {
        if e & 1 != 0 {
            r = mod_mul(r, a, m);
        }
        a = mod_mul(a, a, m);
        e >>= 1;
    }
    r
}

/* Deterministic Miller-Rabin for all 64-bit integers. */
fn is_prime(n: u64) -> bool {
    if n < 2 {
        return false;
    }
    const SMALL: [u64; 12] = [2, 3, 5, 7, 11, 13, 17, 19, 23, 29, 31, 37];
    let mut i = 0usize;
    while i < SMALL.len() {
        if n == SMALL[i] {
            return true;
        }
        if n % SMALL[i] == 0 {
            return false;
        }
        i += 1;
    }
    let mut d = n - 1;
    let mut s = 0u32;
    while d & 1 == 0 {
        d >>= 1;
        s += 1;
    }
    const BASES: [u64; 7] = [2, 325, 9375, 28178, 450775, 9780504, 1795265022];
    i = 0;
    while i < BASES.len() {
        let a = BASES[i] % n;
        if a == 0 {
            i += 1;
            continue;
        }
        let mut x = mod_pow(a, d, n);
        if x == 1 || x == n - 1 {
            i += 1;
            continue;
        }
        let mut composite = true;
        let mut r = 1u32;
        while r < s {
            x = mod_mul(x, x, n);
            if x == n - 1 {
                composite = false;
                break;
            }
            r += 1;
        }
        if composite {
            return false;
        }
        i += 1;
    }
    true
}

fn gcd(mut a: u64, mut b: u64) -> u64 {
    while b != 0 {
        let t = a % b;
        a = b;
        b = t;
    }
    a
}

fn absdiff(a: u64, b: u64) -> u64 {
    if a > b { a - b } else { b - a }
}

fn f(x: u64, c: u64, n: u64) -> u64 {
    let t = mod_mul(x, x, n);
    let s = t.wrapping_add(c);
    if s >= n { s - n } else { s }
}

/* Brent's variant of Pollard rho, with deterministic polynomial constants. */
fn pollard(n: u64) -> u64 {
    if n % 2 == 0 {
        return 2;
    }
    if n % 3 == 0 {
        return 3;
    }
    let mut c = 1u64;
    loop {
        let mut y = 2u64;
        let mut x = 2u64;
        let mut g = 1u64;
        let mut r = 1u64;
        let mut ys = 2u64;
        while g == 1 {
            x = y;
            let mut k = 0u64;
            while k < r {
                y = f(y, c, n);
                k += 1;
            }
            let mut done = 0u64;
            while done < r && g == 1 {
                ys = y;
                let mut q = 1u64;
                let lim = if r - done < 128 { r - done } else { 128 };
                let mut j = 0u64;
                while j < lim {
                    y = f(y, c, n);
                    q = mod_mul(q, absdiff(x, y), n);
                    j += 1;
                }
                g = gcd(q, n);
                done += lim;
            }
            if r > (1u64 << 40) {
                break;
            }
            r = r.saturating_mul(2);
        }
        if g == n {
            g = 1;
            let mut guard = 0u64;
            while g == 1 && guard < (1u64 << 40) {
                ys = f(ys, c, n);
                g = gcd(absdiff(x, ys), n);
                guard += 1;
            }
        }
        if g > 1 && g < n {
            return g;
        }
        c = c.wrapping_add(1);
        if c == 0 {
            c = 1;
        }
    }
}

fn factor_one(n: u64, out_factors: &mut [u64; 64]) -> usize {
    if n < 2 {
        return 0;
    }
    let mut stack = [0u64; 64];
    let mut sp = 1usize;
    stack[0] = n;
    let mut cnt = 0usize;
    while sp > 0 {
        sp -= 1;
        let x = stack[sp];
        if x == 1 {
            continue;
        }
        if is_prime(x) {
            if cnt < out_factors.len() {
                out_factors[cnt] = x;
                cnt += 1;
            }
            continue;
        }
        let d = pollard(x);
        if sp + 2 <= stack.len() {
            stack[sp] = d;
            sp += 1;
            stack[sp] = x / d;
            sp += 1;
        }
    }
    /* Insertion sort keeps factors in nondecreasing order. */
    let mut i = 1usize;
    while i < cnt {
        let v = out_factors[i];
        let mut j = i;
        while j > 0 && out_factors[j - 1] > v {
            out_factors[j] = out_factors[j - 1];
            j -= 1;
        }
        out_factors[j] = v;
        i += 1;
    }
    cnt
}

fn emit_number(n: u64, out: &mut dyn Sink) {
    let mut facs = [0u64; 64];
    let cnt = factor_one(n, &mut facs);
    put_u64(out, n);
    out.write(b":");
    let mut i = 0usize;
    while i < cnt {
        out.write(b" ");
        put_u64(out, facs[i]);
        i += 1;
    }
    out.write(b"\n");
}

fn queue_value(s: &mut Pending, v: u64) -> bool {
    if s.n >= PENDING_CAP {
        return false;
    }
    s.vals[s.n] = v;
    s.n += 1;
    true
}

fn parse_token(tok: &[u8], out: &mut dyn Sink) -> Option<u64> {
    if tok.is_empty() {
        invalid(out, tok);
        return None;
    }
    let digits = if tok[0] == b'+' {
        if tok.len() == 1 {
            invalid(out, tok);
            return None;
        }
        &tok[1..]
    } else {
        tok
    };
    let mut v = 0u64;
    for &c in digits {
        if c < b'0' || c > b'9' {
            invalid(out, tok);
            return None;
        }
        v = match v.checked_mul(10).and_then(|x| x.checked_add((c - b'0') as u64)) {
            Some(x) => x,
            None => {
                invalid(out, tok);
                return None;
            }
        };
    }
    Some(v)
}

fn feed_tokens(data: &[u8], s: &mut Pending, out: &mut dyn Sink, rc: &mut i32) -> Result<(), &'static str> {
    let mut i = 0usize;
    while i < data.len() {
        while i < data.len() && (data[i] == b' ' || data[i] == b'\t' || data[i] == b'\n' || data[i] == b'\r' || data[i] == 0x0b || data[i] == 0x0c) {
            i += 1;
        }
        if i >= data.len() {
            break;
        }
        let st = i;
        while i < data.len() && !(data[i] == b' ' || data[i] == b'\t' || data[i] == b'\n' || data[i] == b'\r' || data[i] == 0x0b || data[i] == 0x0c) {
            i += 1;
        }
        let tok = &data[st..i];
        match parse_token(tok, out) {
            Some(v) => {
                if !queue_value(s, v) {
                    return Err("too many numbers");
                }
            }
            None => *rc = 1,
        }
    }
    Ok(())
}

fn read_stdin_tokens(stdin: &mut Stdin, s: &mut Pending, out: &mut dyn Sink, rc: &mut i32) -> Result<(), &'static str> {
    let mut buf = [0u8; 4096];
    let mut tokbuf = [0u8; 128];
    let mut toklen = 0usize;
    let mut too_long = false;
    loop {
        let r = stdin.read(&mut buf);
        if r == 0 {
            break;
        }
        let mut i = 0usize;
        while i < r {
            let c = buf[i];
            i += 1;
            if c == b' ' || c == b'\t' || c == b'\n' || c == b'\r' || c == 0x0b || c == 0x0c {
                if toklen > 0 || too_long {
                    if !too_long {
                        match parse_token(&tokbuf[..toklen], out) {
                            Some(v) => {
                                if !queue_value(s, v) {
                                    return Err("too many numbers");
                                }
                            }
                            None => *rc = 1,
                        }
                    } else {
                        invalid(out, &tokbuf[..toklen]);
                        *rc = 1;
                    }
                    toklen = 0;
                    too_long = false;
                }
            } else if toklen < tokbuf.len() {
                tokbuf[toklen] = c;
                toklen += 1;
            } else {
                too_long = true;
            }
        }
    }
    if toklen > 0 || too_long {
        if !too_long {
            match parse_token(&tokbuf[..toklen], out) {
                Some(v) => {
                    if !queue_value(s, v) {
                        return Err("too many numbers");
                    }
                }
                None => *rc = 1,
            }
        } else {
            invalid(out, &tokbuf[..toklen]);
            *rc = 1;
        }
    }
    Ok(())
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

/* Table order matches GNU factor's getopt_long table, including the hidden
 * `---debug` option (stored without its leading `--`). */
const LONG_OPTS: [LongOpt; 3] = [
    LongOpt { name: b"-debug", arg: LongArg::No },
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

pub(super) fn cmd_factor(
    _shell: &mut Shell,
    cmd: &Cmd,
    stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    let s = pend();
    s.n = 0;
    let mut rc = 0i32;
    let mut only = false;
    let mut debug = false;
    let mut ops = [0usize; MAX_ARGS];
    let mut nops = 0usize;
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
            if long_is_ambiguous(name) {
                puts(out, "factor: option '");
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
                    puts(out, "factor: unrecognized option '");
                    putb(out, a);
                    puts(out, "'\n");
                    try_help(out);
                    return 1;
                }
            };
            if LONG_OPTS[which].arg == LongArg::No && eq_at.is_some() {
                puts(out, "factor: option '--");
                putb(out, LONG_OPTS[which].name);
                puts(out, "' doesn't allow an argument\n");
                try_help(out);
                return 1;
            }
            if which == 0 {
                debug = true;
            } else if which == 1 {
                puts(out, FACTOR_HELP);
                return 0;
            } else {
                puts(out, "factor (Novus OS nsh) 1.0\n");
                return 0;
            }
            i += 1;
            continue;
        }
        if !only && a.len() > 1 && a[0] == b'-' {
            puts(out, "factor: invalid option -- '");
            out.write(&[a[1]]);
            puts(out, "'\n");
            try_help(out);
            return 1;
        }
        if nops >= MAX_ARGS {
            diag(out, "too many numbers");
            return 1;
        }
        ops[nops] = i;
        nops += 1;
        i += 1;
    }
    if nops == 0 {
        if let Err(msg) = read_stdin_tokens(stdin, s, out, &mut rc) {
            diag(out, msg);
            return 1;
        }
    } else {
        let mut k = 0usize;
        while k < nops {
            let a = cmd.argv[ops[k]];
            match parse_token(a, out) {
                Some(v) => {
                    if !queue_value(s, v) {
                        diag(out, "too many numbers");
                        return 1;
                    }
                }
                None => rc = 1,
            }
            k += 1;
        }
    }
    let mut k = 0usize;
    while k < s.n {
        if debug {
            puts(out, "[using single-precision arithmetic] ");
        }
        emit_number(s.vals[k], out);
        k += 1;
    }
    rc
}
