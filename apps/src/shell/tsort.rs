//! `tsort`: topological sort of a partial order read as token pairs.
//!
//! Every pair of whitespace-separated tokens `A B` means "A precedes B".
//! Blank lines are ignored; an odd token count is an error.  The graph is
//! stored in a fixed 256-node / 8192-byte-name arena (no heap).  Kahn's
//! algorithm emits zero-indegree nodes in insertion order; when a loop is
//! present the remaining nodes are listed after a loop diagnostic and the
//! command exits 1 while still printing the order found so far.

use core::cell::UnsafeCell;
use super::cut::put_filename;
use super::{to_str, Cmd, Sink, Shell, Stdin, MAX_ARGS, PATH_MAX};
use crate::fs;

const TSORT_HELP: &str = concat!(
    "Usage: tsort [OPTION] [FILE]\n",
    "Write totally ordered list consistent with the partial ordering in FILE.\n",
    "\n",
    "With no FILE, or when FILE is -, read standard input.\n",
    "\n",
    "      --help     display this help and exit\n",
    "      --version  output version information and exit\n",
    "\n",
    "GNU coreutils online help: <https://www.gnu.org/software/coreutils/>\n",
    "Report any translation bugs to <https://translationproject.org/team/>\n",
    "Full documentation <https://www.gnu.org/software/coreutils/tsort>\n",
    "or available locally via: info '(coreutils) tsort invocation'\n",
);

const NODE_CAP: usize = 256;
const NAME_CAP: usize = 8192;
const MAX_NAME: usize = 64;
const ROW_BYTES: usize = NODE_CAP / 8;

struct State {
    names: [u8; NAME_CAP],
    starts: [u16; NODE_CAP],
    lens: [u8; NODE_CAP],
    adj: [u8; NODE_CAP * ROW_BYTES],
    indeg: [u16; NODE_CAP],
    used: usize,
    n: usize,
}

unsafe impl Sync for State {}

struct StateCell(UnsafeCell<State>);
unsafe impl Sync for StateCell {}

static STATE: StateCell = StateCell(UnsafeCell::new(State {
    names: [0u8; NAME_CAP],
    starts: [0u16; NODE_CAP],
    lens: [0u8; NODE_CAP],
    adj: [0u8; NODE_CAP * ROW_BYTES],
    indeg: [0u16; NODE_CAP],
    used: 0,
    n: 0,
}));

fn puts(out: &mut dyn Sink, s: &str) {
    out.write(s.as_bytes());
}

fn putb(out: &mut dyn Sink, b: &[u8]) {
    out.write(b);
}

fn diag(out: &mut dyn Sink, name: &[u8], msg: &str) {
    puts(out, "tsort: ");
    put_filename(out, name);
    puts(out, ": ");
    puts(out, msg);
    puts(out, "\n");
}

fn try_help(out: &mut dyn Sink) {
    puts(out, "Try 'tsort --help' for more information.\n");
}

fn st() -> &'static mut State {
    unsafe { &mut *STATE.0.get() }
}

fn reset() {
    let s = st();
    s.used = 0;
    s.n = 0;
    let mut i = 0usize;
    while i < s.adj.len() {
        s.adj[i] = 0;
        i += 1;
    }
    let mut k = 0usize;
    while k < NODE_CAP {
        s.indeg[k] = 0;
        s.lens[k] = 0;
        s.starts[k] = 0;
        k += 1;
    }
}

fn node_name(s: &State, idx: usize) -> &[u8] {
    let a = s.starts[idx] as usize;
    &s.names[a..a + s.lens[idx] as usize]
}

fn add_node(s: &mut State, name: &[u8]) -> Result<usize, &'static str> {
    if name.len() > MAX_NAME {
        return Err("token too long");
    }
    let mut i = 0usize;
    while i < s.n {
        if node_name(s, i) == name {
            return Ok(i);
        }
        i += 1;
    }
    if s.n >= NODE_CAP {
        return Err("too many tokens");
    }
    if s.used + name.len() > NAME_CAP {
        return Err("too many tokens");
    }
    let start = s.used;
    let mut k = 0usize;
    while k < name.len() {
        s.names[s.used + k] = name[k];
        k += 1;
    }
    s.used += name.len();
    s.starts[s.n] = start as u16;
    s.lens[s.n] = name.len() as u8;
    s.n += 1;
    Ok(s.n - 1)
}

fn has_edge(s: &State, u: usize, v: usize) -> bool {
    let at = u * ROW_BYTES + v / 8;
    (s.adj[at] & (1u8 << (v & 7))) != 0
}

fn add_edge(s: &mut State, u: usize, v: usize) -> Result<(), &'static str> {
    /* GNU tsort discards self-loops rather than treating them as a cycle. */
    if u == v || has_edge(s, u, v) {
        return Ok(());
    }
    let at = u * ROW_BYTES + v / 8;
    s.adj[at] |= 1u8 << (v & 7);
    if s.indeg[v] == u16::MAX {
        return Err("too many edges");
    }
    s.indeg[v] += 1;
    Ok(())
}

struct Tok {
    buf: [u8; MAX_NAME + 1],
    len: usize,
    pending: usize,
    have_pending: bool,
    tokens: u64,
}

impl Tok {
    fn new() -> Tok {
        Tok { buf: [0; MAX_NAME + 1], len: 0, pending: 0, have_pending: false, tokens: 0 }
    }

    fn finish(&mut self, s: &mut State) -> Result<(), &'static str> {
        if self.len == 0 {
            return Ok(());
        }
        let idx = add_node(s, &self.buf[..self.len])?;
        self.len = 0;
        self.tokens += 1;
        if self.have_pending {
            add_edge(s, self.pending, idx)?;
            self.have_pending = false;
        } else {
            self.pending = idx;
            self.have_pending = true;
        }
        Ok(())
    }

    fn feed(&mut self, s: &mut State, b: u8) -> Result<(), &'static str> {
        if b == b' ' || b == b'\t' || b == b'\n' || b == b'\r' || b == 0x0b || b == 0x0c {
            self.finish(s)
        } else {
            if self.len > MAX_NAME {
                return Err("token too long");
            }
            if self.len >= self.buf.len() {
                return Err("token too long");
            }
            self.buf[self.len] = b;
            self.len += 1;
            Ok(())
        }
    }
}

fn parse_and_add(s: &mut State, fd: Option<u64>, stdin: &mut Stdin) -> Result<(), &'static str> {
    let mut tok = Tok::new();
    let mut buf = [0u8; 4096];
    loop {
        let r = match fd {
            Some(f) => {
                let x = fs::read(f, &mut buf);
                if x < 0 {
                    return Err("read error");
                }
                x as usize
            }
            None => stdin.read(&mut buf),
        };
        if r == 0 {
            break;
        }
        let mut i = 0usize;
        while i < r {
            tok.feed(s, buf[i])?;
            i += 1;
        }
    }
    tok.finish(s)?;
    if tok.have_pending {
        return Err("input contains an odd number of tokens");
    }
    Ok(())
}

fn open_input(shell: &Shell, name: &[u8], out: &mut dyn Sink) -> Option<u64> {
    if name.is_empty() {
        diag(out, name, "No such file or directory");
        return None;
    }
    let mut abs = [0u8; PATH_MAX];
    let n = shell.abs_path(name, &mut abs);
    if n == 0 {
        diag(out, name, "No such file or directory");
        return None;
    }
    let ap = to_str(&abs[..n]);
    match fs::stat(ap) {
        None => { diag(out, name, "No such file or directory"); None }
        Some(st) if st.mode == fs::MODE_DIR => { diag(out, name, "Is a directory"); None }
        Some(_) => match fs::open(ap, false) {
            Some(fd) => Some(fd),
            None => { diag(out, name, "Permission denied"); None }
        },
    }
}

fn print_name(s: &State, idx: usize, out: &mut dyn Sink) {
    out.write(node_name(s, idx));
    out.write(b"\n");
}

#[derive(PartialEq)]
enum LongArg {
    No,
}

struct LongOpt {
    name: &'static [u8],
    arg: LongArg,
}

const LONG_OPTS: [LongOpt; 2] = [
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

pub(super) fn cmd_tsort(
    shell: &mut Shell,
    cmd: &Cmd,
    stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    let mut ops = [0usize; MAX_ARGS];
    let mut nops = 0usize;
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
            if long_is_ambiguous(name) {
                puts(out, "tsort: option '");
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
                    puts(out, "tsort: unrecognized option '");
                    putb(out, a);
                    puts(out, "'\n");
                    try_help(out);
                    return 1;
                }
            };
            if LONG_OPTS[which].arg == LongArg::No && eq_at.is_some() {
                puts(out, "tsort: option '--");
                putb(out, LONG_OPTS[which].name);
                puts(out, "' doesn't allow an argument\n");
                try_help(out);
                return 1;
            }
            if which == 0 {
                puts(out, TSORT_HELP);
                return 0;
            } else {
                puts(out, "tsort (Novus OS nsh) 1.0\n");
                return 0;
            }
        }
        if !only && a.len() > 1 && a[0] == b'-' {
            puts(out, "tsort: invalid option -- '");
            out.write(&[a[1]]);
            puts(out, "'\n");
            try_help(out);
            return 1;
        }
        if nops >= MAX_ARGS {
            puts(out, "tsort: too many operands\n");
            return 1;
        }
        ops[nops] = i;
        nops += 1;
        i += 1;
    }
    if nops > 1 {
        puts(out, "tsort: extra operand '");
        putb(out, cmd.argv[ops[1]]);
        puts(out, "'\n");
        try_help(out);
        return 1;
    }
    let name: &[u8] = if nops == 1 { cmd.argv[ops[0]] } else { b"-" };
    reset();
    let s = st();
    let res = if name == b"-" {
        parse_and_add(s, None, stdin)
    } else {
        if !name.is_empty() {
            let mut abs = [0u8; PATH_MAX];
            let an = shell.abs_path(name, &mut abs);
            if an > 0 && matches!(fs::stat(to_str(&abs[..an])), Some(st) if st.mode == fs::MODE_DIR) {
                return 0;
            }
        }
        let fd = match open_input(shell, name, out) {
            Some(f) => f,
            None => return 1,
        };
        let r = parse_and_add(s, Some(fd), stdin);
        fs::close(fd);
        r
    };
    if let Err(msg) = res {
        diag(out, name, msg);
        return 1;
    }
    let n = s.n;
    if n == 0 {
        return 0;
    }
    let mut indeg = [0u16; NODE_CAP];
    let mut queue = [0u16; NODE_CAP];
    let mut order = [0u16; NODE_CAP];
    let mut k = 0usize;
    while k < n {
        indeg[k] = s.indeg[k];
        k += 1;
    }
    let mut qh = 0usize;
    let mut qt = 0usize;
    k = 0;
    while k < n {
        if indeg[k] == 0 {
            queue[qt] = k as u16;
            qt += 1;
        }
        k += 1;
    }
    let mut on = 0usize;
    while qh < qt {
        let u = queue[qh] as usize;
        qh += 1;
        order[on] = u as u16;
        on += 1;
        let mut v = 0usize;
        while v < n {
            if has_edge(s, u, v) {
                if indeg[v] > 0 {
                    indeg[v] -= 1;
                }
                if indeg[v] == 0 {
                    queue[qt] = v as u16;
                    qt += 1;
                }
            }
            v += 1;
        }
    }
    let mut rc = 0i32;
    /* GNU tsort prints every acyclic node before reporting the cycle. */
    k = 0;
    while k < on {
        print_name(s, order[k] as usize, out);
        k += 1;
    }
    if on < n {
        rc = 1;
        puts(out, "tsort: ");
        put_filename(out, name);
        puts(out, ": input contains a loop:\n");
        k = 0;
        while k < n {
            if indeg[k] > 0 {
                puts(out, "tsort: ");
                print_name(s, k, out);
            }
            k += 1;
        }
        k = 0;
        while k < n {
            if indeg[k] > 0 {
                print_name(s, k, out);
            }
            k += 1;
        }
    }
    rc
}
