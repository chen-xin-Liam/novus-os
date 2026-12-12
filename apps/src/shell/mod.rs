//! `nsh` shell engine: a small, allocator-free command interpreter.
//!
//! Everything here runs in a `#![no_std]` binary with no heap, so state is
//! kept in fixed arrays and output goes through a [`Sink`] trait the terminal
//! (or a command-substitution capture buffer) implements. The engine talks to
//! the kernel only through the `fs` and `sinfo` wrappers.
//!
//! Design boundaries that matter:
//!
//! * Paths are resolved to the single root `/`, with mount points redirecting
//!   subtrees to other volumes (see `path`). The shell owns the cwd; the
//!   kernel never sees a relative path.
//! * There is no fork/exec: builtins run inline, external commands are
//!   registered apps launched through `sinfo::spawn_name`, and `|` / `$(...)`
//!   are sequential captures rather than concurrent processes.

#![allow(dead_code)]

pub mod cmds;
mod search;
pub mod parse;
pub mod path;
pub mod update;
pub mod crypto;

use crate::fs;

pub use path::PATH_MAX;

pub const MAX_ARGS: usize = 40;
pub const SCRATCH: usize = 1536;
pub const WORD_MAX: usize = 256;
pub const VAR_MAX: usize = 32;
pub const HIST_MAX: usize = 64;
/// Longest command line kept in the history ring. It matches the interactive
/// input limit (nsh's `INPUT_MAX`), so a recalled entry is the line that was
/// typed instead of a prefix of it: at 128 a 150-character command came back
/// through Up-arrow already cut, and running it did something else.
pub const HIST_LINE_MAX: usize = 192;
/// How many aliases may be expanded on the way to one command. Eight is more
/// than any real chain and still bounded, so a ring of aliases reports itself
/// instead of running until the stack is gone.
pub const SHELL_AEXP_MAX: usize = 8;

/// Anything the shell can write to: the terminal window, or a capture buffer
/// used for `$(...)` and pipes.
pub trait Sink {
    fn write(&mut self, data: &[u8]);
    /// `clear` asks the real terminal to wipe its scrollback; a capture buffer
    /// ignores it.
    fn clear_screen(&mut self) {}
}

/// In-memory buffer that implements [`Sink`]; used for command substitution
/// and for the middle of a pipeline.
pub struct Capture {
    pub buf: [u8; 4096],
    pub len: usize,
}

impl Capture {
    pub fn new() -> Capture {
        Capture {
            buf: [0u8; 4096],
            len: 0,
        }
    }
}

impl Sink for Capture {
    fn write(&mut self, data: &[u8]) {
        let n = (self.len + data.len()).min(self.buf.len());
        self.buf[self.len..n].copy_from_slice(&data[..n - self.len]);
        self.len = n;
    }
}

/// One pipeline stage's standard input.
///
/// A pipeline used to be a single 4 KiB array in `Shell::run_statement`:
/// whatever a stage wrote past 4096 bytes was dropped without a word, so
/// `tree / | wc -c` and `wc -c < big.txt` both answered 4096 for any larger
/// file. A stage's output now spills to a scratch file and the consumer reads
/// that descriptor in chunks; the in-memory form stays for the small case and
/// for a file system that refuses the scratch file.
pub const SPILL_RAM: usize = 4096;

pub struct Stdin {
    ram: [u8; SPILL_RAM],
    len: usize,
    pos: usize,
    fd: Option<u64>,
}

impl Stdin {
    pub fn new() -> Stdin {
        Stdin {
            ram: [0u8; SPILL_RAM],
            len: 0,
            pos: 0,
            fd: None,
        }
    }

    /// Input that fits in memory; anything past [`SPILL_RAM`] was already cut
    /// by the producer, which reports that separately.
    pub fn from_bytes(data: &[u8]) -> Stdin {
        let mut s = Stdin::new();
        let n = data.len().min(SPILL_RAM);
        s.ram[..n].copy_from_slice(&data[..n]);
        s.len = n;
        s
    }

    pub fn from_fd(fd: u64) -> Stdin {
        let mut s = Stdin::new();
        s.fd = Some(fd);
        s
    }

    pub fn reset(&mut self) {
        self.len = 0;
        self.pos = 0;
        self.fd = None;
    }

    /// Fill `buf` with the next chunk of input; 0 means end of input.
    pub fn read(&mut self, buf: &mut [u8]) -> usize {
        if self.pos < self.len {
            let n = (self.len - self.pos).min(buf.len());
            buf[..n].copy_from_slice(&self.ram[self.pos..self.pos + n]);
            self.pos += n;
            return n;
        }
        match self.fd {
            Some(fd) => {
                let r = fs::read(fd, buf);
                if r <= 0 {
                    0
                } else {
                    r as usize
                }
            }
            None => 0,
        }
    }

    pub fn fd(&self) -> Option<u64> {
        self.fd
    }

    /// Hand the pending input to another statement and leave this one empty.
    /// The descriptor is not closed: whoever opened it still owns it, so the
    /// alias path cannot close a pipe the caller is still going to close.
    pub fn take(&mut self) -> Stdin {
        core::mem::replace(self, Stdin::new())
    }
}

/// Pipeline stage output: memory while it fits, the scratch descriptor after.
pub struct SpillSink {
    buf: [u8; SPILL_RAM],
    len: usize,
    fd: Option<u64>,
    /// True once bytes had to be dropped because there was no file to spill to.
    cut: bool,
    ok: bool,
}

impl SpillSink {
    pub fn new(fd: Option<u64>) -> SpillSink {
        SpillSink {
            buf: [0u8; SPILL_RAM],
            len: 0,
            fd,
            cut: false,
            ok: true,
        }
    }
    pub fn spilled(&self) -> bool {
        self.fd.is_some()
    }
    pub fn cut(&self) -> bool {
        self.cut
    }
    pub fn ok(&self) -> bool {
        self.ok
    }
    pub fn bytes(&self) -> &[u8] {
        &self.buf[..self.len]
    }
}

impl Sink for SpillSink {
    fn write(&mut self, data: &[u8]) {
        if !self.ok {
            return;
        }
        if let Some(fd) = self.fd {
            /* Everything goes to the file from now on: flush what is still in
             * memory first so the order survives the switch. */
            if self.len != 0 {
                if !fs::write_all(fd, &self.buf[..self.len]) {
                    self.ok = false;
                    return;
                }
                self.len = 0;
            }
            if !fs::write_all(fd, data) {
                self.ok = false;
            }
            return;
        }
        let room = self.buf.len() - self.len;
        let n = room.min(data.len());
        self.buf[self.len..self.len + n].copy_from_slice(&data[..n]);
        self.len += n;
        if n < data.len() {
            self.cut = true;
        }
    }
}

/// Output redirected to a file, written as it is produced.
///
/// `> file` used to run the command into a 4 KiB [`Capture`] and then write
/// that buffer out: `ls > list.txt` was fine, but `cat big.bin > copy.bin`
/// produced a 4 KiB copy of a larger file and reported success, and `>>`
/// inherited the same ceiling. Streaming to the descriptor the redirection
/// opened removes both the cap and the second copy; the Sink stays tiny
/// because [`fs::write_all`] already splits into kernel-sized writes.
pub struct FileSink {
    fd: u64,
    ok: bool,
}

impl FileSink {
    pub fn new(fd: u64) -> FileSink {
        FileSink { fd, ok: true }
    }
    pub fn ok(&self) -> bool {
        self.ok
    }
}

impl Sink for FileSink {
    fn write(&mut self, data: &[u8]) {
        if self.ok && !fs::write_all(self.fd, data) {
            self.ok = false;
        }
    }
}

/// One parsed command (a pipeline stage): its argument vector, which points
/// into the scratch buffer passed to [`parse::parse_command`], and any
/// redirections attached to it.
pub struct Cmd<'a> {
    pub argv: [&'a [u8]; MAX_ARGS],
    pub argc: usize,
    pub redir_in: Option<&'a [u8]>,
    pub redir_out: Option<&'a [u8]>,
    pub append: bool,
    /// A word outgrew the parse buffer. The truncated text can name a
    /// different file than the one the user typed, so the statement is
    /// refused instead of being run on the shorter name.
    pub too_long: bool,
}

impl<'a> Cmd<'a> {
    pub fn new() -> Cmd<'a> {
        Cmd {
            argv: [&[]; MAX_ARGS],
            argc: 0,
            redir_in: None,
            redir_out: None,
            append: false,
            too_long: false,
        }
    }
}

#[derive(Clone, Copy)]
struct Var {
    name: [u8; 16],
    val: [u8; 64],
    nlen: usize,
    vlen: usize,
}

#[derive(Clone, Copy)]
struct Alias {
    name: [u8; 16],
    val: [u8; 64],
    nlen: usize,
    vlen: usize,
}

/// The interactive shell's persistent state.
pub struct Shell {
    pub cwd: [u8; PATH_MAX],
    pub cwd_len: usize,
    pub sys_port: u64,
    pub cmd_aliases: bool,
    pub last: i32,
    vars: [Var; VAR_MAX],
    vcount: usize,
    aliases: [Alias; 16],
    acount: usize,
    /// Alias names already expanded on the way to the command being run. The
    /// ordinary redefinition `alias ls='ls -l'` expands to a command that
    /// starts with the very same name, so without this stack the shell
    /// re-expanded itself until the kernel stack gave out.
    aexp_name: [[u8; 16]; SHELL_AEXP_MAX],
    aexp_nlen: [usize; SHELL_AEXP_MAX],
    aexp_count: usize,
    hist: [[u8; HIST_LINE_MAX]; HIST_MAX],
    hist_len: [usize; HIST_MAX],
    hcount: usize,
    sdepth: usize,
    /// Scratch-file ring for pipe stages: the last index handed out, and the
    /// one whose file is still open for the next stage to read.
    spill_seq: u32,
    spill_live: u32,
}

impl Shell {
    pub fn new(sys_port: u64) -> Shell {
        let mut s = Shell {
            cwd: [0u8; PATH_MAX],
            cwd_len: 1,
            sys_port,
            cmd_aliases: false,
            last: 0,
            vars: [Var {
                name: [0u8; 16],
                val: [0u8; 64],
                nlen: 0,
                vlen: 0,
            }; VAR_MAX],
            vcount: 0,
            aliases: [Alias {
                name: [0u8; 16],
                val: [0u8; 64],
                nlen: 0,
                vlen: 0,
            }; 16],
            acount: 0,
            aexp_name: [[0u8; 16]; SHELL_AEXP_MAX],
            aexp_nlen: [0usize; SHELL_AEXP_MAX],
            aexp_count: 0,
            hist: [[0u8; HIST_LINE_MAX]; HIST_MAX],
            hist_len: [0usize; HIST_MAX],
            hcount: 0,
            sdepth: 0,
            spill_seq: 0,
            spill_live: 0,
        };
        s.cwd[0] = b'/';
        /* A home directory that exists. The standard tree gives every user
         * /Users/alice, but a volume seeded without a user tree (a live
         * medium, an image copied without it) has no such directory, and
         * then `cd` and `~` fail with "no such file or directory". Create
         * it when the volume accepts writes, and fall back to the root when
         * it does not - a shell without a home is still a usable shell. */
        {
            let home = core::str::from_utf8(path::DEFAULT_HOME).unwrap_or("/");
            if fs::stat(home).is_none() {
                let _ = fs::mkdir("/Users");
                let _ = fs::mkdir(home);
            }
            if fs::stat(home).is_some() {
                s.set_var(b"HOME", path::DEFAULT_HOME);
            } else {
                s.set_var(b"HOME", b"/");
            }
        }
        s.set_var(b"PWD", b"/");
        s.set_var(b"USER", b"user");
        s.set_var(b"SHELL", b"nsh");
        s
    }

    /// Resolve `input` to an absolute path using the cwd, writing into `out`.
    pub fn abs_path(&self, input: &[u8], out: &mut [u8]) -> usize {
        /* `~` is this shell's home, not a fixed path: the volume may not
         * carry a user tree, and the home falls back to the root then. */
        if input.first() == Some(&b'~') {
            let home = self.get_var(b"HOME").unwrap_or(b"/");
            let mut tmp = [0u8; PATH_MAX];
            let mut n = 0usize;

            while n < home.len() && n + 1 < tmp.len() {
                tmp[n] = home[n];
                n += 1;
            }
            let mut i = 1usize;
            while i < input.len() && n + 1 < tmp.len() {
                tmp[n] = input[i];
                n += 1;
                i += 1;
            }
            return path::normalize(&self.cwd[..self.cwd_len], &tmp[..n], out);
        }
        path::normalize(&self.cwd[..self.cwd_len], input, out)
    }

    pub fn set_var(&mut self, name: &[u8], val: &[u8]) {
        // Update an existing variable when present.
        for v in self.vars.iter_mut().take(self.vcount) {
            if v.nlen == name.len() && &v.name[..v.nlen] == name {
                let n = fit_bytes(val, 64);
                v.val[..n].copy_from_slice(&val[..n]);
                v.vlen = n;
                return;
            }
        }
        if self.vcount < VAR_MAX {
            let i = self.vcount;
            let n = fit_bytes(name, 16);
            self.vars[i].name[..n].copy_from_slice(&name[..n]);
            self.vars[i].nlen = n;
            let m = fit_bytes(val, 64);
            self.vars[i].val[..m].copy_from_slice(&val[..m]);
            self.vars[i].vlen = m;
            self.vcount += 1;
        }
    }

    pub fn get_var(&self, name: &[u8]) -> Option<&[u8]> {
        for v in self.vars.iter().take(self.vcount) {
            if v.nlen == name.len() && &v.name[..v.nlen] == name {
                return Some(&v.val[..v.vlen]);
            }
        }
        None
    }

    pub fn del_var(&mut self, name: &[u8]) {
        let mut i = 0;
        while i < self.vcount {
            if self.vars[i].nlen == name.len() && &self.vars[i].name[..self.vars[i].nlen] == name {
                self.vars[i] = self.vars[self.vcount - 1].clone();
                self.vcount -= 1;
            } else {
                i += 1;
            }
        }
    }

    pub fn set_alias(&mut self, name: &[u8], val: &[u8]) {
        for a in self.aliases.iter_mut().take(self.acount) {
            if a.nlen == name.len() && &a.name[..a.nlen] == name {
                let n = fit_bytes(val, 64);
                a.val[..n].copy_from_slice(&val[..n]);
                a.vlen = n;
                return;
            }
        }
        if self.acount < 16 {
            let i = self.acount;
            let n = fit_bytes(name, 16);
            self.aliases[i].name[..n].copy_from_slice(&name[..n]);
            self.aliases[i].nlen = n;
            let m = fit_bytes(val, 64);
            self.aliases[i].val[..m].copy_from_slice(&val[..m]);
            self.aliases[i].vlen = m;
            self.acount += 1;
        }
    }

    pub fn get_alias(&self, name: &[u8]) -> Option<&[u8]> {
        for a in self.aliases.iter().take(self.acount) {
            if a.nlen == name.len() && &a.name[..a.nlen] == name {
                return Some(&a.val[..a.vlen]);
            }
        }
        None
    }

    /// True when `name` is already being expanded further up the stack: the
    /// command it expanded to starts with the same word, and expanding it
    /// again would never finish.
    pub fn alias_in_flight(&self, name: &[u8]) -> bool {
        for i in 0..self.aexp_count {
            if self.aexp_nlen[i] == name.len() && &self.aexp_name[i][..self.aexp_nlen[i]] == name {
                return true;
            }
        }
        false
    }

    /// Push an alias onto the expansion stack. Returns false when the stack is
    /// full, which only happens with a chain longer than SHELL_AEXP_MAX.
    pub fn alias_enter(&mut self, name: &[u8]) -> bool {
        if self.aexp_count >= SHELL_AEXP_MAX {
            return false;
        }
        let n = fit_bytes(name, 16);
        self.aexp_name[self.aexp_count][..n].copy_from_slice(&name[..n]);
        self.aexp_nlen[self.aexp_count] = n;
        self.aexp_count += 1;
        true
    }

    pub fn alias_leave(&mut self) {
        if self.aexp_count > 0 {
            self.aexp_count -= 1;
        }
    }

    /// Push a command line into the history ring.
    pub fn push_history(&mut self, line: &[u8]) {
        if line.is_empty() {
            return;
        }
        let i = if self.hcount < HIST_MAX {
            let i = self.hcount;
            self.hcount += 1;
            i
        } else {
            /* Shift the ring down by one (cheap: HIST_MAX is small). The
             * length array has to move with the text: shifting only `hist`
             * left every entry after the first wrap reporting the length of
             * the command that used to sit one slot earlier, so `history`
             * printed truncated lines - or, when the stale length was longer,
             * the leftover tail of an older command - and Up-arrow recalled
             * that same mangled line to run again. */
            for k in 1..HIST_MAX {
                self.hist[k - 1] = self.hist[k];
                self.hist_len[k - 1] = self.hist_len[k];
            }
            HIST_MAX - 1
        };
        /* Record the real length: callers index the entry as a byte slice,
         * and a full HIST_LINE_MAX array would hand them trailing zeros. */
        let n = fit_bytes(line, HIST_LINE_MAX);
        self.hist[i][..n].copy_from_slice(&line[..n]);
        /* Clear what the slot held before. A shorter command must not be
         * followed by the tail of the longer one it replaced if any length
         * ever disagrees with the text again. */
        for b in self.hist[i][n..].iter_mut() {
            *b = 0;
        }
        self.hist_len[i] = n;
    }

    pub fn history(&self, idx: usize) -> Option<&[u8]> {
        if idx < self.hcount {
            // History is stored oldest..newest in the first `hcount` slots;
            // callers pass a 0-based offset from the start.
            Some(&self.hist[idx][..self.hist_len[idx]])
        } else {
            None
        }
    }

    pub fn history_len(&self) -> usize {
        self.hcount
    }

    /// Build the prompt string `user@novus:<cwd>$ ` into `out`.
    pub fn prompt(&self, out: &mut [u8]) -> usize {
        let prefix = b"user@novus:";
        let mut n = 0;
        for &b in prefix.iter().chain(self.cwd[..self.cwd_len].iter()) {
            if n < out.len() {
                out[n] = b;
                n += 1;
            }
        }
        if n + 2 <= out.len() {
            out[n] = b'$';
            out[n + 1] = b' ';
            n += 2;
        }
        n
    }

    /// Run a whole command line (one logical input line). Returns the exit
    /// status of the last command.
    pub fn run_line(&mut self, line: &[u8], out: &mut dyn Sink) -> i32 {
        self.run_line_with(line, out, None)
    }

    /// Like [`Shell::run_line`], but the first statement's first stage reads
    /// `stdin` instead of an empty stream. Alias expansion needs this: `echo
    /// hi | c` with `alias c=cat` used to start a brand-new statement inside
    /// the expansion, so `cat` saw no input at all and the pipeline's data
    /// stayed behind in the caller.
    pub fn run_line_inherit(
        &mut self,
        line: &[u8],
        out: &mut dyn Sink,
        stdin: &mut Stdin,
    ) -> i32 {
        self.run_line_with(line, out, Some(stdin))
    }

    fn run_line_with(
        &mut self,
        line: &[u8],
        out: &mut dyn Sink,
        mut inh: Option<&mut Stdin>,
    ) -> i32 {
        let mut pos = 0usize;
        let len = line.len();
        let mut skip = false;
        while pos <= len {
            let (sep, next) = scan_sep(line, pos);
            let stmt = trim(&line[pos..sep]);
            if !stmt.is_empty() && !skip {
                if has_bg_amp(stmt) {
                    /* `cmd &` asks for a background job. There are none, and
                     * the character used to travel into the command as an
                     * ordinary operand: `echo hi &` printed "hi &", `ls &`
                     * reported a file called "&", and a long build written as
                     * `make & exit` looked accepted while the shell stayed
                     * blocked. Refuse the statement instead of inventing a
                     * meaning it does not have. */
                    out.write(b"nsh: background jobs ('&') are not supported\n");
                    self.last = 2;
                } else {
                    self.last = self.run_statement(stmt, out, inh.take());
                }
            }
            /* Classify the separator the scan just stopped at. Passing `pos`
             * (the start of the statement that was just run) instead of `sep`
             * made every kind look like "plain `;`", so `&&` and `||` never
             * gated anything: `grep missing /nope && echo hit` printed `hit`
             * and `false || echo no` printed `no`, both sides always ran. */
            match sep_kind(line, sep) {
                2 => skip = self.last != 0, // &&
                3 => skip = self.last == 0, // ||
                _ => skip = false,
            }
            pos = next;
            if sep == len {
                break;
            }
        }
        self.last
    }

    /// Like [`Shell::run_line`] but for `$(...)`: bumps the substitution depth
    /// so nested scratch buffers do not clobber each other, and aborts deep
    /// nesting rather than risk a stack overflow.
    pub fn run_subst(&mut self, line: &[u8], out: &mut dyn Sink) -> i32 {
        if self.sdepth >= 3 {
            return -1;
        }
        self.sdepth += 1;
        let r = self.run_line(line, out);
        self.sdepth -= 1;
        r
    }

    /// Run one `;`-/`&&`/`||`-separated statement, which may be a pipeline of
    /// `|`-separated commands. `inh` supplies the input of the first stage
    /// when the caller already has one (alias expansion inside a pipeline).
    fn run_statement(
        &mut self,
        stmt: &[u8],
        out: &mut dyn Sink,
        inh: Option<&mut Stdin>,
    ) -> i32 {
        let mut ranges: [(usize, usize); 8] = [(0, 0); 8];
        let n = scan_pipe(stmt, &mut ranges);
        if n == 0 {
            return 0;
        }

        // Stdin for the current stage: a descriptor for `< file` and for the
        // spill file a previous stage wrote, memory otherwise. An inherited
        // descriptor is moved in whole; closing it stays with its owner.
        let mut stdin = match inh {
            Some(s) => s.take(),
            None => Stdin::new(),
        };
        let mut stdin_fd: Option<u64> = None;

        let mut scratch = [0u8; SCRATCH];
        let mut status = 0i32;

        for i in 0..n {
            let seg = &stmt[ranges[i].0..ranges[i].1];
            let cmd = parse::parse_command(self, seg, &mut scratch);
            let is_last = i + 1 == n;

            if cmd.too_long {
                /* The word buffer is PATH_MAX bytes. Anything larger used to
                 * be cut silently, so a long path resolved to a shorter one
                 * (often a different, existing file) and a long argument was
                 * quietly mangled. Refuse the statement and say why. */
                if let Some(f) = stdin_fd.take() {
                    fs::close(f);
                }
                self.clear_spill();
                out.write(b"nsh: argument too long (max ");
                {
                    let mut d = [0u8; 4];
                    let mut v = PATH_MAX - 1;
                    let mut dn = 0usize;
                    while v > 0 {
                        d[dn] = b'0' + (v % 10) as u8;
                        v /= 10;
                        dn += 1;
                    }
                    while dn > 0 {
                        dn -= 1;
                        out.write(&d[dn..dn + 1]);
                    }
                }
                out.write(b" bytes)\n");
                return 1;
            }

            if i == 0 {
                if let Some(path) = cmd.redir_in {
                    match self.open_input(path) {
                        Some(fd) => {
                            stdin = Stdin::from_fd(fd);
                            stdin_fd = Some(fd);
                        }
                        None => {
                            /* A missing `< file` used to read as an empty
                             * stream, so `wc -l < typo.txt` printed 0 without
                             * a word instead of failing. */
                            out.write(b"nsh: cannot open: ");
                            out.write(path);
                            out.write(b"\n");
                            return 1;
                        }
                    }
                }
            }

            if is_last && cmd.redir_out.is_some() {
                /* Stream straight into the file. A missing target is reported
                 * here instead of being swallowed as an empty write_file. */
                let mut abs = [0u8; PATH_MAX];
                let an = self.abs_path(cmd.redir_out.unwrap(), &mut abs);
                if an == 0 {
                    out.write(b"nsh: redirect: path too long\n");
                    return 1;
                }
                let ap = to_str(&abs[..an]);
                /* `>` empties the target through O_TRUNC inside open(). It
                 * used to unlink first and create afterwards, so a full disk
                 * (or a failure in between) left the user with no file at all
                 * where a shell with truncate leaves an empty one. */
                let flags = if cmd.append { fs::CREATE } else { fs::CREATE | fs::TRUNC };
                match fs::open_flags(ap, flags) {
                    None => {
                        out.write(b"nsh: redirect: cannot open ");
                        out.write(ap.as_bytes());
                        out.write(b"\n");
                        return 1;
                    }
                    Some(fd) => {
                        if cmd.append && fs::lseek(fd, 0, fs::SEEK_END) < 0 {
                            fs::close(fd);
                            out.write(b"nsh: redirect: cannot seek ");
                            out.write(ap.as_bytes());
                            out.write(b"\n");
                            return 1;
                        }
                        let mut fsink = FileSink::new(fd);
                        status = cmds::run(self, &cmd, &mut stdin, &mut fsink);
                        fs::close(fd);
                        if !fsink.ok() {
                            out.write(b"nsh: redirect: write failed\n");
                            status = 1;
                        }
                    }
                }
            } else if is_last {
                status = cmds::run(self, &cmd, &mut stdin, out);
            } else {
                /* Middle stage: spill so the next one is not limited to a
                 * 4 KiB window. If no scratch file can be created the stage
                 * still runs into memory, and the cut is reported instead of
                 * being passed on as if the stream had ended there. */
                let (fd, at) = self.open_spill();
                let mut sink = SpillSink::new(fd);
                status = cmds::run(self, &cmd, &mut stdin, &mut sink);
                if let Some(f) = stdin_fd.take() {
                    fs::close(f);
                }
                stdin.reset();
                if let Some(f) = fd {
                    if !sink.ok() || fs::lseek(f, 0, fs::SEEK_SET) < 0 {
                        out.write(b"nsh: pipe: write failed\n");
                        fs::close(f);
                        self.drop_spill(at);
                        status = 1;
                    } else {
                        stdin = Stdin::from_fd(f);
                        stdin_fd = Some(f);
                        self.keep_spill(at);
                    }
                } else {
                    if sink.cut() {
                        out.write(b"nsh: pipe: output truncated at 4096 bytes\n");
                    }
                    stdin = Stdin::from_bytes(sink.bytes());
                }
            }
        }
        if let Some(f) = stdin_fd.take() {
            fs::close(f);
        }
        self.clear_spill();
        status
    }

    /// Open `path` (relative to cwd) for reading.
    fn open_input(&self, path: &[u8]) -> Option<u64> {
        let mut abs = [0u8; PATH_MAX];
        let n = self.abs_path(path, &mut abs);
        if n == 0 {
            return None;
        }
        fs::open(to_str(&abs[..n]), false)
    }

    /// Open a scratch file for one middle pipeline stage, if any directory
    /// will take it. Returns the descriptor and the spill index to keep or
    /// drop afterwards.
    fn open_spill(&mut self) -> (Option<u64>, u32) {
        const DIRS: [&str; 3] = ["/temp", "/tmp", "/"];
        self.spill_seq = self.spill_seq.wrapping_add(1);
        let seq = self.spill_seq;
        for dir in DIRS {
            let mut p = [0u8; 40];
            let n = spill_path(dir, seq, &mut p);
            let ap = to_str(&p[..n]);
            let _ = fs::unlink(ap);
            if let Some(fd) = fs::open(ap, true) {
                return (Some(fd), seq);
            }
        }
        /* Nothing writable: stay in memory and let the caller report the cut. */
        (None, seq)
    }

    /// Remember the scratch file of the stage that just ran, so the next one
    /// can drop it once it has been read.
    fn keep_spill(&mut self, seq: u32) {
        self.spill_live = seq;
    }

    fn drop_spill(&mut self, seq: u32) {
        self.remove_spill(seq);
        if self.spill_live == seq {
            self.spill_live = 0;
        }
    }

    fn remove_spill(&self, seq: u32) {
        const DIRS: [&str; 3] = ["/temp", "/tmp", "/"];
        for dir in DIRS {
            let mut p = [0u8; 40];
            let n = spill_path(dir, seq, &mut p);
            let _ = fs::unlink(to_str(&p[..n]));
        }
    }

    fn clear_spill(&mut self) {
        if self.spill_live != 0 {
            let seq = self.spill_live;
            self.spill_live = 0;
            self.remove_spill(seq);
        }
    }

    /// Read a whole file (relative to cwd) into `buf`. Returns bytes read.
    pub fn read_file(&self, path: &[u8], buf: &mut [u8]) -> usize {
        let mut abs = [0u8; PATH_MAX];
        let n = self.abs_path(path, &mut abs);
        if n == 0 {
            return 0;
        }
        let ap = to_str(&abs[..n]);
        let fd = match fs::open(ap, false) {
            Some(f) => f,
            None => return 0,
        };
        /* The descriptor table holds TASK_FD_MAX entries per task and the
         * shell never exits, so every open that is not closed again is one
         * step towards "ls stopped printing anything". Before this the fd
         * was simply dropped here: a dozen cats or a glob per command
         * exhausted the table and the terminal looked dead. */
        let size = match fs::stat(ap) {
            Some(st) => st.size as usize,
            None => {
                fs::close(fd);
                return 0;
            }
        };
        let want = size.min(buf.len());
        let got = fs::read(fd, &mut buf[..want]);
        fs::close(fd);
        if got < 0 {
            0
        } else {
            got as usize
        }
    }

    /// Write `data` to a file. `append == false` empties the file in place
    /// (O_TRUNC, so a crash between the two syscalls cannot lose the entry);
    /// `append == true` concatenates onto the existing contents.
    pub fn write_file(&self, path: &[u8], data: &[u8], append: bool) -> bool {
        let mut abs = [0u8; PATH_MAX];
        let n = self.abs_path(path, &mut abs);
        if n == 0 {
            return false;
        }
        let ap = to_str(&abs[..n]);

        if !append {
            /* O_TRUNC, not unlink + create: the kernel empties the file now,
             * and the entry stays in the directory if anything goes wrong
             * after this call. */
            let fd = match fs::open_flags(ap, fs::CREATE | fs::TRUNC) {
                Some(f) => f,
                None => return false,
            };
            let ok = fs::write_all(fd, data);
            fs::close(fd);
            ok
        } else {
            /* Append is a seek, not a re-read. The old code read the previous
             * content into one 4 KiB buffer, deleted the file and wrote the
             * copy back: everything past the first block of the file was
             * dropped, and appending a file to itself did not work at all.
             * open() does not truncate, so seek to the end and write there. */
            let fd = match fs::open(ap, true) {
                Some(f) => f,
                None => return false,
            };
            if fs::lseek(fd, 0, fs::SEEK_END) < 0 {
                fs::close(fd);
                return false;
            }
            let ok = fs::write_all(fd, data);
            fs::close(fd);
            ok
        }
    }
}

/// Convert bytes to a `&str`, substituting a placeholder for anything that is
/// not valid UTF-8 (file names are expected to be UTF-8).
pub fn to_str(b: &[u8]) -> &str {
    core::str::from_utf8(b).unwrap_or("<?>")
}

/// Byte length of the longest prefix of `b` that fits in `max` bytes without
/// splitting a codepoint. Every fixed-size name buffer uses this.
pub fn fit_bytes(b: &[u8], max: usize) -> usize {
    let mut n = b.len().min(max);
    while n > 0 && n < b.len() && (b[n] & 0xC0) == 0x80 {
        n -= 1;
    }
    n
}

pub fn trim(b: &[u8]) -> &[u8] {
    let mut s = 0;
    let mut e = b.len();
    while s < e && (b[s] == b' ' || b[s] == b'\t' || b[s] == b'\r' || b[s] == b'\n') {
        s += 1;
    }
    while e > s && (b[e - 1] == b' ' || b[e - 1] == b'\t' || b[e - 1] == b'\r' || b[e - 1] == b'\n') {
        e -= 1;
    }
    &b[s..e]
}

/// Does this statement carry a top-level `&` of its own? `&&` is a separator
/// and never reaches here (scan_sep cuts the statement at it), so any single
/// ampersand outside quotes is a request for a background job.
fn has_bg_amp(stmt: &[u8]) -> bool {
    let mut pos = 0usize;
    while pos < stmt.len() {
        let c = stmt[pos];
        if c == b'\'' || c == b'"' {
            let q = c;
            pos += 1;
            while pos < stmt.len() && stmt[pos] != q {
                pos += 1;
            }
            pos += 1;
            continue;
        }
        if c == b'&' {
            return true;
        }
        pos += 1;
    }
    false
}

/// Find the next statement separator (`;`, `&&`, `||`) at the top level
/// (outside quotes). Returns `(sep_index, next_pos)`; `sep_index == len` means
/// end of line.
fn scan_sep(line: &[u8], mut pos: usize) -> (usize, usize) {
    let len = line.len();
    while pos < len {
        let c = line[pos];
        if c == b'\'' || c == b'"' {
            let q = c;
            pos += 1;
            while pos < len && line[pos] != q {
                pos += 1;
            }
            if pos < len {
                pos += 1;
            }
            continue;
        }
        if c == b';' {
            return (pos, pos + 1);
        }
        if c == b'&' && pos + 1 < len && line[pos + 1] == b'&' {
            return (pos, pos + 2);
        }
        if c == b'|' && pos + 1 < len && line[pos + 1] == b'|' {
            return (pos, pos + 2);
        }
        pos += 1;
    }
    (len, len)
}

/// Classify the separator starting at `pos` (0 none, 1 `;`, 2 `&&`, 3 `||`).
fn sep_kind(line: &[u8], pos: usize) -> u8 {
    if pos >= line.len() {
        return 0;
    }
    match line[pos] {
        b';' => 1,
        b'&' => 2,
        b'|' => 3,
        _ => 0,
    }
}

/// Split a statement into pipeline stages on top-level `|`. Fills `ranges`
/// (up to 8) and returns the count.
fn scan_pipe(stmt: &[u8], ranges: &mut [(usize, usize); 8]) -> usize {
    let len = stmt.len();
    let mut start = 0usize;
    let mut pos = 0usize;
    let mut count = 0usize;
    while pos <= len && count < ranges.len() {
        if pos < len {
            let c = stmt[pos];
            if c == b'\'' || c == b'"' {
                let q = c;
                pos += 1;
                while pos < len && stmt[pos] != q {
                    pos += 1;
                }
                if pos < len {
                    pos += 1;
                }
                continue;
            }
            if c == b'$' && pos + 1 < len && stmt[pos + 1] == b'(' {
                /* A pipe inside `$( ... )` belongs to the substitution, not
                 * to this statement: splitting there used to hand the second
                 * stage the text `head -1)` and leave the substitution
                 * unterminated, so `echo $(cat f | head -1)` printed the
                 * error of a file really named `-1)`. Walk to the matching
                 * bracket, honouring quotes on the way. */
                let mut depth = 0usize;
                let mut q = 0u8;
                while pos < len {
                    let d = stmt[pos];
                    if q != 0 {
                        if d == q {
                            q = 0;
                        }
                    } else if d == b'\'' || d == b'"' {
                        q = d;
                    } else if d == b'(' {
                        depth += 1;
                    } else if d == b')' {
                        depth -= 1;
                        if depth == 0 {
                            pos += 1;
                            break;
                        }
                    }
                    pos += 1;
                }
                continue;
            }
            if c == b'|' {
                let seg = trim(&stmt[start..pos]);
                if !seg.is_empty() {
                    ranges[count] = (start, pos);
                    count += 1;
                }
                pos += 1;
                start = pos;
                continue;
            }
            pos += 1;
        } else {
            let seg = trim(&stmt[start..pos]);
            if !seg.is_empty() {
                ranges[count] = (start, pos);
                count += 1;
            }
            break;
        }
    }
    count
}

/// `"<dir>/.nshpipe<seq>"` into `out`, returning the length. The name carries
/// the sequence number so a pipeline nested in `$( ... )` cannot read the
/// scratch file its parent is still feeding.
fn spill_path(dir: &str, seq: u32, out: &mut [u8; 40]) -> usize {
    const NAME: &[u8] = b"/.nshpipe";
    let mut n = 0usize;

    for &b in dir.as_bytes() {
        if n < out.len() {
            out[n] = b;
            n += 1;
        }
    }
    for &b in NAME {
        if n < out.len() {
            out[n] = b;
            n += 1;
        }
    }
    let mut digits = [0u8; 10];
    let mut d = 0usize;
    let mut v = seq;
    loop {
        digits[d] = b'0' + (v % 10) as u8;
        d += 1;
        v /= 10;
        if v == 0 {
            break;
        }
    }
    while d > 0 {
        d -= 1;
        if n < out.len() {
            out[n] = digits[d];
            n += 1;
        }
    }
    n
}

