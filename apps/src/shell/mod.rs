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
pub mod cc_engine;
pub mod cc;
mod scan;
mod arith;
pub mod applets;
mod search;
pub mod parse;
pub mod path;
pub mod update;
pub mod crypto;
mod wcwidth;
mod cut;
mod uniq;
mod tac;
mod tr;
mod truncate;
mod tsort;
mod seq;
mod fmt;
mod sum;
mod fslink;
mod basenc;
mod pathchk;
mod printenv;
mod b2sum;
mod dd;
mod patch;
mod sync;
mod ident;
mod pr;
mod diff;
mod host;
mod help;
mod file;
mod cal;
mod dircolors;
mod strings;
mod xxd;
mod shred;
mod fold;
mod expand;
mod column;
mod factor;
mod nproc;
mod hostid;
mod tty;
mod users;
mod uptime;
mod who;
mod umask;
mod dirstack;
mod letcmd;
mod getopts;
mod numfmt;
mod unexpand;
mod paste;
mod tee;
mod cksum;
mod cmp;
mod comm;
mod base32;
mod base64;
mod pathops;
mod nl;
mod md5sum;
mod sha1sum;
mod sha224sum;
mod sha256sum;
mod sha384sum;
mod sha512sum;
mod sha3sum;
mod shuf;
mod split;
mod csplit;
mod sort;
mod od;
mod join;
mod rev;
mod awk;
mod bc;
mod dc;
mod sed;
mod xargs;
mod archive_cli;
mod netspeed_cli;

/* Statement/pipeline cutting lives in `scan.rs` so the host selftest can
 * compile it on its own; `trim` keeps its old `shell::trim` name. */
pub use scan::trim;
use scan::{check_syntax, comment_start, has_bg_amp, scan_pipe, scan_sep, sep_kind};

use crate::fs;

/// Cut any leading reserved-word `!` tokens off a statement. A `!` is only
/// reserved when it stands alone as a word (followed by whitespace, end of
/// statement or a shell metacharacter); `!echo`, `echo !`, `\!` and quoted
/// `'!'` stay ordinary words. Each `!` toggles the result, so `! ! true`
/// behaves like `true`. Returns the remaining statement and whether the
/// pipeline is negated.
fn strip_bang_prefix(mut stmt: &[u8]) -> (&[u8], bool) {
    let mut neg = false;
    loop {
        while !stmt.is_empty()
            && (stmt[0] == b' ' || stmt[0] == b'\t' || stmt[0] == b'\r' || stmt[0] == b'\n')
        {
            stmt = &stmt[1..];
        }
        if !stmt.is_empty() && stmt[0] == b'!' {
            let boundary = stmt.len() == 1
                || matches!(
                    stmt[1],
                    b' ' | b'\t' | b'\r' | b'\n' | b';' | b'&' | b'|' | b'<' | b'>' | b'(' | b')'
                );
            if boundary {
                neg = !neg;
                stmt = &stmt[1..];
                continue;
            }
        }
        break;
    }
    (trim(stmt), neg)
}

/// Apply a leading `!` to a pipeline status: success becomes 1 and every
/// non-zero status becomes 0, as POSIX `! pipeline` requires.
fn neg_status(st: i32, negate: bool) -> i32 {
    if !negate {
        st
    } else if st == 0 {
        1
    } else {
        0
    }
}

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
/// Command locations remembered by the `hash` builtin. Small fixed table,
/// like the alias and variable tables.
pub const HASH_MAX: usize = 16;
pub const HASH_NAME_MAX: usize = 48;
pub const HASH_PATH_MAX: usize = 96;
/// How many aliases may be expanded on the way to one command. Eight is more
/// than any real chain and still bounded, so a ring of aliases reports itself
/// instead of running until the stack is gone.
pub const SHELL_AEXP_MAX: usize = 8;
/// Positional parameters (`set -- a b`, `$1`, `$#`, `$@`) are kept in a
/// fixed table like everything else: `$1`..`$8`, each up to 64 bytes.
pub const POS_MAX: usize = 8;
pub const POS_LEN: usize = 64;
/// Cap for the pending xtrace text (see [`Shell::flush_trace`]). One trace
/// line is at most a few hundred bytes; a whole substitution nest shares the
/// buffer, and anything past the cap is dropped rather than corrupting the
/// terminal output.
pub const TRACE_MAX: usize = 2048;
/// Pending error text queued while a command substitution is capturing its
/// output (`set -u` inside `$(...)` must not end up in the captured value).
pub const PEND_ERR_MAX: usize = 512;

/// Anything the shell can write to: the terminal window, or a capture buffer
/// used for `$(...)` and pipes.
pub trait Sink {
    fn write(&mut self, data: &[u8]);
    /// Write an error diagnostic. Interactive and capture sinks have one
    /// stream, so the default forwards to `write`; `printf -v` keeps formatted
    /// data in a variable while diagnostics still go to the shell's output.
    fn write_err(&mut self, data: &[u8]) {
        self.write(data);
    }
    /// `clear` asks the real terminal to wipe its scrollback; a capture buffer
    /// ignores it.
    fn clear_screen(&mut self) {}
    /// True for a sink backed by an interactive terminal; `--color=auto`
    /// uses this to decide whether ANSI escapes are appropriate.
    fn is_tty(&self) -> bool {
        false
    }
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
/// Saved directories kept by pushd/popd (the current directory is separate).
pub const DIR_STACK_MAX: usize = 15;

pub struct Stdin {
    ram: [u8; SPILL_RAM],
    len: usize,
    pos: usize,
    fd: Option<u64>,
    /// True only for a real redirected regular file (`< file`), so tools can
    /// tell it from a pipeline whose spill happens to be a regular scratch
    /// file internally (GNU sees the latter as a pipe).
    regular_file: bool,
}

impl Stdin {
    pub fn new() -> Stdin {
        Stdin {
            ram: [0u8; SPILL_RAM],
            len: 0,
            pos: 0,
            fd: None,
            regular_file: false,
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
        s.regular_file = true;
        s
    }

    /// Input handed over by a pipeline spill file: a descriptor internally,
    /// but semantically a pipe rather than `< regular-file`.
    pub fn from_pipe_fd(fd: u64) -> Stdin {
        let mut s = Stdin::new();
        s.fd = Some(fd);
        s
    }

    pub fn is_regular_file(&self) -> bool {
        self.fd.is_some() && self.regular_file
    }

    pub fn reset(&mut self) {
        self.len = 0;
        self.pos = 0;
        self.fd = None;
        self.regular_file = false;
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
    /// `<<EOF` was parsed: `redir_in` holds the delimiter (not a path) and
    /// the body lives in [`Shell::heredoc_buf`], collected interactively by
    /// the line reader before the statement ran.
    pub heredoc: bool,
    /// A word outgrew the parse buffer. The truncated text can name a
    /// different file than the one the user typed, so the statement is
    /// refused instead of being run on the shorter name.
    pub too_long: bool,
    /// A redirection asked for a descriptor other than stdin (0) or the one
    /// merged output stream (1), e.g. `2>err.log`. stdout and stderr share a
    /// single sink in nsh, so writing only stderr somewhere cannot be honoured;
    /// the statement is refused rather than silently sending stdout along.
    pub bad_fd: bool,
    /// Status of the last `$(...)` expanded while parsing this command, or 0
    /// when there was none. A command that is only assignments reports it, so
    /// `x=$(false)` fails like bash (and `set -e` acts on it).
    pub subst_status: i32,
}

impl<'a> Cmd<'a> {
    pub fn new() -> Cmd<'a> {
        Cmd {
            argv: [&[]; MAX_ARGS],
            argc: 0,
            redir_in: None,
            redir_out: None,
            append: false,
            heredoc: false,
            too_long: false,
            bad_fd: false,
            subst_status: 0,
        }
    }
}

/// The `/dev/null` sink: output redirected there is dropped, input redirected
/// from it is an empty stream. The VFS has no /dev tree, so the shell treats
/// the conventional path specially - `cmd >/dev/null` and `< /dev/null` used
/// to fail with "cannot open /dev/null".
pub struct NullSink;

impl Sink for NullSink {
    fn write(&mut self, _data: &[u8]) {}
}

#[derive(Clone, Copy)]
struct Var {
    name: [u8; 16],
    val: [u8; 64],
    nlen: usize,
    vlen: usize,
    exported: bool,
    readonly: bool,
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
    /// Heredoc body collected by `collect_heredoc()` for the next statement
    /// whose [`Cmd::heredoc`] flag is set (fed to stdin via from_bytes).
    heredoc_buf: [u8; SPILL_RAM],
    heredoc_len: usize,
    heredoc_pending: bool,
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
    hash_name: [[u8; HASH_NAME_MAX]; HASH_MAX],
    hash_nlen: [usize; HASH_MAX],
    hash_path: [[u8; HASH_PATH_MAX]; HASH_MAX],
    hash_plen: [usize; HASH_MAX],
    hash_hits: [u32; HASH_MAX],
    hash_count: usize,
    sdepth: usize,
    /// Scratch-file ring for pipe stages: the last index handed out, and the
    /// one whose file is still open for the next stage to read.
    spill_seq: u32,
    spill_live: u32,
    /// Set by the `exit` builtin: the status the shell wants to end with.
    /// `run_line` stops at the statement that set it and refuses to run further
    /// lines; the terminal process reads it after `run_line` and exits. A
    /// command substitution saves and restores it, so `$(exit 3)` only ends the
    /// substitution.
    pub exit_code: Option<i32>,
    /// Positional parameters: `set -- a b c` fills these, `shift` drops the
    /// front ones, and `$#` / `$1`..`$9` / `$@` / `$*` read them.
    pos: [[u8; POS_LEN]; POS_MAX],
    pos_len: [usize; POS_MAX],
    pcount: usize,
    /// Arithmetic-expansion failure from the last parse (`$((1/0))`): the
    /// statement runner refuses the command with status 1 before it runs.
    arith_err: Option<&'static str>,
    /// Parameter-expansion error state (`${NAME:?word}`, or `set -u` on an
/// unset parameter; see `raise_xerr`): the message is written and the
    /// statement refused by the runner.
    xerr: bool,
    xerr_name: [u8; 32],
    xerr_nlen: usize,
    xerr_msg: [u8; 128],
    xerr_mlen: usize,
    /// Set by `run_statement` when an arithmetic or `${NAME:?word}` error
    /// refused the statement; `run_line_with` then stops running the rest of
    /// the line (`echo a; echo $((1/0)); echo b` prints `a`, the error, and
    /// not `b`, matching an interactive shell that returns to the prompt).
    abort_line: bool,
    /// Nesting depth of `eval` (see `cmd_eval`): `eval 'eval ...'` would
    /// otherwise recurse through `run_line` until the kernel stack runs out.
    pub eval_depth: usize,
    /// Number of sourced scripts currently executing (`source`/`.`). `return`
    /// is only legal while this is non-zero.
    pub source_depth: usize,
    /// Pending `return [n]` signal from the current sourced script. Cleared by
    /// the enclosing `cmd_source`, which turns it into the script status.
    pub return_req: Option<i32>,
    /// `set -e`: a failing command that is the final command of an AND-OR
    /// list ends the shell with that status (see `run_line_with`).
    pub opt_e: bool,
    /// `set -x`: print every command as `+ args` before running it.
    pub opt_x: bool,
    /// `set -o pipefail`: a pipeline reports its rightmost non-zero stage
    /// instead of the last stage's status.
    pub opt_pipefail: bool,
    /// `set -u`: expanding an unset parameter (or reading one in arithmetic)
    /// refuses the current statement with `nsh: NAME: unbound variable`.
    pub opt_u: bool,
    /// File-creation mode mask shown and updated by the `umask` builtin.
    pub umask: u16,
    /// Scan state kept across `getopts` calls: the `OPTIND` value the saved
    /// offset belongs to, and the byte offset inside that argument.
    pub getopts_ind: usize,
    pub getopts_off: usize,
    /// Directory stack for pushd/popd: entries 0..dir_stack_count, index 0
    /// most recently saved; `cwd` is always the top of the logical stack.
    pub dir_stack: [[u8; PATH_MAX]; DIR_STACK_MAX],
    pub dir_stack_len: [usize; DIR_STACK_MAX],
    pub dir_stack_count: usize,
    /// True while running a statement whose failure is exempt from `-e`
    /// (anything followed by `&&` or `||`). `eval` inherits it so `-e` stays
    /// quiet inside an exempt compound command.
    e_suppress: bool,
    /// Extra `+` characters for the xtrace prefix: one level per `$(...)`
    /// and per `eval`.
    pub trace_depth: usize,
    /// Pending xtrace text. Expansions inside `$(...)` parse while the only
    /// sink in hand is the capture buffer, and xtrace must not end up in the
    /// captured value; lines are queued here and written to the real output
    /// by the outermost `run_stages`.
    trace_buf: [u8; TRACE_MAX],
    trace_len: usize,
    /// Error messages produced inside a `$(...)` capture. The capture sink
    /// must only receive the command output, so the message is queued here
    /// and written to the outer sink by the outermost `run_stages`.
    pend_err: [u8; PEND_ERR_MAX],
    pend_len: usize,
    /// Result of the most recent `$(...)` in the command being parsed; moved
    /// into `Cmd::subst_status` once parsing finishes and reset before the
    /// next stage.
    pub last_subst: i32,
}

/// Snapshot of the positional parameters (see `Shell::save_pos`).
#[derive(Clone, Copy)]
pub struct PosSaved {
    pos: [[u8; POS_LEN]; POS_MAX],
    pos_len: [usize; POS_MAX],
    pcount: usize,
}

impl Shell {
    pub fn new(sys_port: u64) -> Shell {
        let mut s = Shell {
            heredoc_buf: [0u8; SPILL_RAM],
            heredoc_len: 0,
            heredoc_pending: false,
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
                exported: false,
                readonly: false,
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
            hash_name: [[0u8; HASH_NAME_MAX]; HASH_MAX],
            hash_nlen: [0usize; HASH_MAX],
            hash_path: [[0u8; HASH_PATH_MAX]; HASH_MAX],
            hash_plen: [0usize; HASH_MAX],
            hash_hits: [0u32; HASH_MAX],
            hash_count: 0,
            sdepth: 0,
            spill_seq: 0,
            spill_live: 0,
            exit_code: None,
            pos: [[0u8; POS_LEN]; POS_MAX],
            pos_len: [0usize; POS_MAX],
            pcount: 0,
            arith_err: None,
            xerr: false,
            xerr_name: [0u8; 32],
            xerr_nlen: 0,
            xerr_msg: [0u8; 128],
            xerr_mlen: 0,
            abort_line: false,
            eval_depth: 0,
            source_depth: 0,
            return_req: None,
            opt_e: false,
            opt_x: false,
            opt_pipefail: false,
            opt_u: false,
            umask: 0o022,
            getopts_ind: 0,
            getopts_off: 0,
            dir_stack: [[0u8; PATH_MAX]; DIR_STACK_MAX],
            dir_stack_len: [0usize; DIR_STACK_MAX],
            dir_stack_count: 0,
            e_suppress: false,
            trace_depth: 0,
            trace_buf: [0u8; TRACE_MAX],
            trace_len: 0,
            pend_err: [0u8; PEND_ERR_MAX],
            pend_len: 0,
            last_subst: 0,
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
        /* The startup environment is exported like bash's inherited HOME,
         * PWD, USER and SHELL. Ordinary `NAME=value` assignments are not. */
        s.set_var_exported(b"HOME", true);
        s.set_var_exported(b"PWD", true);
        s.set_var_exported(b"USER", true);
        s.set_var_exported(b"SHELL", true);
        s
    }

    /// Resolve `input` to an absolute path using the cwd, writing into `out`.
    pub fn abs_path(&self, input: &[u8], out: &mut [u8]) -> usize {
        /* `~` is this shell's home, not a fixed path: the volume may not
         * carry a user tree, and the home falls back to the root then.
         *
         * Only a bare `~` and `~/...` are the home. `~name` is another user's
         * home, and this system has no user database to ask, so expanding it
         * as "home" and gluing the name on produced a path that does not
         * exist anywhere: `cd ~X` from a home of /Users/alice went to
         * /Users/aliceX, and if such a directory happened to exist the shell
         * silently landed in it instead of complaining about the name. Leave
         * `~name` alone; the path then fails as itself and the message names
         * what was typed. */
        let tilde_home = input.first() == Some(&b'~') &&
            (input.len() == 1 || input[1] == b'/');
        if tilde_home {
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
            self.vars[i].exported = false;
            self.vars[i].readonly = false;
            self.vcount += 1;
        }
    }

    /// Whether a variable is currently exported (`export -p`, `env`).
    pub fn is_var_exported(&self, name: &[u8]) -> bool {
        for v in self.vars.iter().take(self.vcount) {
            if v.nlen == name.len() && &v.name[..v.nlen] == name {
                return v.exported;
            }
        }
        false
    }

    /// Whether a variable has the read-only attribute (`readonly`).
    pub fn is_var_readonly(&self, name: &[u8]) -> bool {
        for v in self.vars.iter().take(self.vcount) {
            if v.nlen == name.len() && &v.name[..v.nlen] == name {
                return v.readonly;
            }
        }
        false
    }

    /// Mark a variable read-only, creating it empty if it does not exist.
    pub fn mark_var_readonly(&mut self, name: &[u8]) {
        if self.get_var(name).is_none() {
            self.set_var(name, b"");
        }
        for v in self.vars.iter_mut().take(self.vcount) {
            if v.nlen == name.len() && &v.name[..v.nlen] == name {
                v.readonly = true;
                return;
            }
        }
    }

    /// Change a variable's export attribute without touching its value.
    pub fn set_var_exported(&mut self, name: &[u8], on: bool) {
        for v in self.vars.iter_mut().take(self.vcount) {
            if v.nlen == name.len() && &v.name[..v.nlen] == name {
                v.exported = on;
                return;
            }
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

    /// Number of variables currently set (`env`, `set` listing).
    pub fn var_count(&self) -> usize {
        self.vcount
    }

    /// The `idx`-th variable as `(name, value)`; `None` past the end.
    pub fn var_at(&self, idx: usize) -> Option<(&[u8], &[u8])> {
        if idx < self.vcount {
            let v = &self.vars[idx];
            Some((&v.name[..v.nlen], &v.val[..v.vlen]))
        } else {
            None
        }
    }

    /// Replace the positional parameters with `args` (`set -- ...`). The
    /// pieces are copied: callers pass slices of the parse scratch buffer,
    /// which is gone when the next statement is parsed.
    pub fn set_positional(&mut self, args: &[&[u8]]) {
        self.pcount = 0;
        for (k, a) in args.iter().enumerate() {
            if k >= POS_MAX {
                break;
            }
            let n = fit_bytes(a, POS_LEN);
            self.pos[k][..n].copy_from_slice(&a[..n]);
            self.pos_len[k] = n;
            self.pcount = k + 1;
        }
        for k in self.pcount..POS_MAX {
            self.pos_len[k] = 0;
        }
    }

    pub fn positional_count(&self) -> usize {
        self.pcount
    }

    /// Opaque copy of the positional-parameter table, used by `source FILE
    /// ARG...` to restore the caller's arguments after the sourced script.
    pub fn save_pos(&self) -> PosSaved {
        PosSaved { pos: self.pos, pos_len: self.pos_len, pcount: self.pcount }
    }

    pub fn restore_pos(&mut self, saved: PosSaved) {
        self.pos = saved.pos;
        self.pos_len = saved.pos_len;
        self.pcount = saved.pcount;
    }

    /// The 1-based positional parameter `idx` (`$1` is `idx == 1`).
    pub fn positional(&self, idx: usize) -> Option<&[u8]> {
        if idx >= 1 && idx <= self.pcount {
            Some(&self.pos[idx - 1][..self.pos_len[idx - 1]])
        } else {
            None
        }
    }

    /// Drop the first `n` positional parameters. Returns false (and changes
    /// nothing) when `n` is larger than the current count, as POSIX `shift`
    /// must fail without shifting.
    pub fn shift_positional(&mut self, n: usize) -> bool {
        if n > self.pcount {
            return false;
        }
        let left = self.pcount - n;
        for k in 0..left {
            self.pos[k] = self.pos[k + n];
            self.pos_len[k] = self.pos_len[k + n];
        }
        for k in left..self.pcount {
            self.pos[k] = [0u8; POS_LEN];
            self.pos_len[k] = 0;
        }
        self.pcount = left;
        true
    }

    /// Record an arithmetic-expansion failure found while parsing a command
    /// (`$((1/0))`, `$((1+))`). Only the first error is kept.
    pub fn set_arith_err(&mut self, e: &'static str) {
        if self.arith_err.is_none() {
            self.arith_err = Some(e);
        }
    }

    /// Take the pending arithmetic error, if any.
    pub fn take_arith_err(&mut self) -> Option<&'static str> {
        self.arith_err.take()
    }

    /// Record a `${NAME:?word}` failure: the statement must be refused with
    /// `nsh: NAME: message` and status 1. Only the first error is kept.
    pub fn raise_xerr(&mut self, name: &[u8], msg: &[u8]) {
        if self.xerr {
            return;
        }
        self.xerr = true;
        self.xerr_nlen = name.len().min(32);
        self.xerr_name[..self.xerr_nlen].copy_from_slice(&name[..self.xerr_nlen]);
        self.xerr_mlen = msg.len().min(128);
        self.xerr_msg[..self.xerr_mlen].copy_from_slice(&msg[..self.xerr_mlen]);
    }

    pub fn has_xerr(&self) -> bool {
        self.xerr
    }

    /// Write the pending parameter error to `out` and clear it.
    pub fn write_xerr(&mut self, out: &mut dyn Sink) {
        if !self.xerr {
            return;
        }
        self.xerr = false;
        out.write(b"nsh: ");
        out.write(&self.xerr_name[..self.xerr_nlen]);
        out.write(b": ");
        out.write(&self.xerr_msg[..self.xerr_mlen]);
        out.write(b"\n");
    }

    /// Queue the pending parameter error for the outermost statement runner
    /// instead of writing it to the current sink, so `$(echo $x)` captures
    /// an empty string while the message still reaches the real output.
    pub fn defer_xerr(&mut self) {
        if !self.xerr {
            return;
        }
        self.xerr = false;
        let mut msg = [0u8; 200];
        let mut n = 0usize;
        for &b in b"nsh: " {
            msg[n] = b;
            n += 1;
        }
        for &b in &self.xerr_name[..self.xerr_nlen] {
            msg[n] = b;
            n += 1;
        }
        msg[n] = b':';
        n += 1;
        msg[n] = b' ';
        n += 1;
        for &b in &self.xerr_msg[..self.xerr_mlen] {
            msg[n] = b;
            n += 1;
        }
        msg[n] = b'\n';
        n += 1;
        let room = PEND_ERR_MAX - self.pend_len;
        let take = n.min(room);
        self.pend_err[self.pend_len..self.pend_len + take].copy_from_slice(&msg[..take]);
        self.pend_len += take;
    }

    /// Write queued parameter errors to the outer sink and clear the queue.
    pub fn flush_pend_err(&mut self, out: &mut dyn Sink) {
        if self.pend_len > 0 {
            out.write(&self.pend_err[..self.pend_len]);
            self.pend_len = 0;
        }
    }

    pub fn del_var(&mut self, name: &[u8]) {
        let mut i = 0;
        while i < self.vcount {
            if self.vars[i].nlen == name.len() && &self.vars[i].name[..self.vars[i].nlen] == name {
                if self.vars[i].readonly { return; }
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

    /// Remove one alias (`unalias name`), keeping the others in the order
    /// they were defined so `alias` still lists them that way. Returns false
    /// when the name was not defined.
    pub fn del_alias(&mut self, name: &[u8]) -> bool {
        let mut i = 0usize;
        while i < self.acount {
            if self.aliases[i].nlen == name.len() && &self.aliases[i].name[..self.aliases[i].nlen] == name {
                for k in i + 1..self.acount {
                    self.aliases[k - 1] = self.aliases[k];
                }
                self.acount -= 1;
                self.aliases[self.acount] = Alias {
                    name: [0u8; 16],
                    val: [0u8; 64],
                    nlen: 0,
                    vlen: 0,
                };
                return true;
            }
            i += 1;
        }
        false
    }

    /// Drop every alias (`unalias -a`).
    pub fn clear_aliases(&mut self) {
        for a in self.aliases.iter_mut() {
            *a = Alias {
                name: [0u8; 16],
                val: [0u8; 64],
                nlen: 0,
                vlen: 0,
            };
        }
        self.acount = 0;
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

    /// `history -c`: forget every recorded line.
    pub fn clear_history(&mut self) {
        self.hcount = 0;
    }

    /// `history -d offset`: drop one 0-based entry, shifting newer lines down.
    pub fn remove_history(&mut self, idx: usize) -> bool {
        if idx >= self.hcount {
            return false;
        }
        for k in idx + 1..self.hcount {
            self.hist[k - 1] = self.hist[k];
            self.hist_len[k - 1] = self.hist_len[k];
        }
        self.hcount -= 1;
        self.hist_len[self.hcount] = 0;
        true
    }

    pub fn hash_count(&self) -> usize {
        self.hash_count
    }

    pub fn hash_entry(&self, idx: usize) -> Option<(&[u8], &[u8], u32)> {
        if idx < self.hash_count {
            Some((
                &self.hash_name[idx][..self.hash_nlen[idx]],
                &self.hash_path[idx][..self.hash_plen[idx]],
                self.hash_hits[idx],
            ))
        } else {
            None
        }
    }

    pub fn hash_lookup(&self, name: &[u8]) -> Option<&[u8]> {
        for i in 0..self.hash_count {
            if &self.hash_name[i][..self.hash_nlen[i]] == name {
                return Some(&self.hash_path[i][..self.hash_plen[i]]);
            }
        }
        None
    }

    pub fn hash_put(&mut self, name: &[u8], path: &[u8]) -> bool {
        if name.is_empty() || name.len() >= HASH_NAME_MAX || path.len() >= HASH_PATH_MAX {
            return false;
        }
        let mut slot = self.hash_count;
        for i in 0..self.hash_count {
            if &self.hash_name[i][..self.hash_nlen[i]] == name {
                slot = i;
                break;
            }
        }
        if slot == self.hash_count {
            if self.hash_count >= HASH_MAX {
                return false;
            }
            self.hash_name[slot][..name.len()].copy_from_slice(name);
            self.hash_nlen[slot] = name.len();
            self.hash_count += 1;
        }
        self.hash_path[slot][..path.len()].copy_from_slice(path);
        for b in self.hash_path[slot][path.len()..].iter_mut() {
            *b = 0;
        }
        self.hash_plen[slot] = path.len();
        self.hash_hits[slot] = 0;
        true
    }

    pub fn hash_remove(&mut self, name: &[u8]) -> bool {
        for i in 0..self.hash_count {
            if &self.hash_name[i][..self.hash_nlen[i]] == name {
                for k in i + 1..self.hash_count {
                    self.hash_name[k - 1] = self.hash_name[k];
                    self.hash_nlen[k - 1] = self.hash_nlen[k];
                    self.hash_path[k - 1] = self.hash_path[k];
                    self.hash_plen[k - 1] = self.hash_plen[k];
                    self.hash_hits[k - 1] = self.hash_hits[k];
                }
                self.hash_count -= 1;
                self.hash_nlen[self.hash_count] = 0;
                self.hash_plen[self.hash_count] = 0;
                self.hash_hits[self.hash_count] = 0;
                return true;
            }
        }
        false
    }

    pub fn hash_clear(&mut self) {
        for i in 0..self.hash_count {
            self.hash_nlen[i] = 0;
            self.hash_plen[i] = 0;
            self.hash_hits[i] = 0;
        }
        self.hash_count = 0;
    }

    /// Build the prompt string `<user>@novus:<cwd>$ ` into `out`. The
    /// user name comes from the USER variable when set (the text console
    /// sets it from the session after login / "root" on a live medium) and
    /// falls back to "user"; root keeps the traditional `#` terminator.
    pub fn prompt(&self, out: &mut [u8]) -> usize {
        let user: &[u8] = match self.get_var(b"USER") {
            Some(v) if !v.is_empty() => v,
            _ => b"user",
        };
        let mut n = 0;
        for &b in user.iter().chain(b"@novus:".iter())
            .chain(self.cwd[..self.cwd_len].iter()) {
            if n < out.len() {
                out[n] = b;
                n += 1;
            }
        }
        if n + 2 <= out.len() {
            out[n] = if user == b"root" { b'#' } else { b'$' };
            out[n + 1] = b' ';
            n += 2;
        }
        n
    }

    /// Length of a UTF-8 sequence starting with `b`, or 0 when `b` cannot
    /// start one. Used by xtrace quoting to pass well-formed UTF-8 through
    /// unchanged while escaping stray high bytes the way bash's `$'...'`
    /// form does.
    fn trace_utf8_len(b: u8) -> usize {
        if b < 0x80 {
            1
        } else if b & 0xE0 == 0xC0 {
            2
        } else if b & 0xF0 == 0xE0 {
            3
        } else if b & 0xF8 == 0xF0 {
            4
        } else {
            0
        }
    }

    fn trace_push(&mut self, b: u8) {
        if self.trace_len < TRACE_MAX {
            self.trace_buf[self.trace_len] = b;
            self.trace_len += 1;
        }
    }

    fn trace_puts(&mut self, s: &[u8]) {
        for &b in s {
            self.trace_push(b);
        }
    }

    /// `+`, `++`, ... followed by one space (see `trace_depth`).
    fn trace_prefix(&mut self) {
        for _ in 0..=self.trace_depth {
            self.trace_push(b'+');
        }
        self.trace_push(b' ');
    }

    /// Quote one word for xtrace following bash's rules: empty -> `''`;
    /// printable words with no shell metacharacter stay bare (with `#`/`~`
    /// quoted only at the first byte); anything with a metacharacter or a
    /// space is single-quoted, with an embedded `'` written `'\''`; a word
    /// holding a control byte or malformed UTF-8 uses `$'...'` with the named
    /// `\a\b\t\n\v\f\r\E` escapes, `\\` / `\'`, and three-digit octal for
    /// the rest.
    fn trace_quote(&mut self, word: &[u8]) {
        if word.is_empty() {
            self.trace_puts(b"''");
            return;
        }
        let mut ansic = false;
        let mut i = 0usize;
        while i < word.len() {
            let b = word[i];
            if b < 0x20 || b == 0x7f {
                ansic = true;
                break;
            }
            if b < 0x80 {
                i += 1;
                continue;
            }
            let n = Self::trace_utf8_len(b);
            if n == 0 || i + n > word.len() || word[i + 1..i + n].iter().any(|&c| c & 0xC0 != 0x80) {
                ansic = true;
                break;
            }
            i += n;
        }
        if ansic {
            self.trace_puts(b"$'");
            let mut i = 0usize;
            while i < word.len() {
                let b = word[i];
                if b >= 0x80 {
                    let n = Self::trace_utf8_len(b);
                    if n > 1 && i + n <= word.len() && word[i + 1..i + n].iter().all(|&c| c & 0xC0 == 0x80) {
                        for k in 0..n {
                            self.trace_push(word[i + k]);
                        }
                        i += n;
                        continue;
                    }
                    self.trace_push(b'\\');
                    self.trace_push(b'0' + ((b >> 6) & 7));
                    self.trace_push(b'0' + ((b >> 3) & 7));
                    self.trace_push(b'0' + (b & 7));
                    i += 1;
                    continue;
                }
                match b {
                    7 => self.trace_puts(b"\\a"),
                    8 => self.trace_puts(b"\\b"),
                    9 => self.trace_puts(b"\\t"),
                    10 => self.trace_puts(b"\\n"),
                    11 => self.trace_puts(b"\\v"),
                    12 => self.trace_puts(b"\\f"),
                    13 => self.trace_puts(b"\\r"),
                    27 => self.trace_puts(b"\\E"),
                    b'\\' => self.trace_puts(b"\\\\"),
                    b'\'' => self.trace_puts(b"\\'"),
                    0x20..=0x7e => self.trace_push(b),
                    _ => {
                        self.trace_push(b'\\');
                        self.trace_push(b'0' + ((b >> 6) & 7));
                        self.trace_push(b'0' + ((b >> 3) & 7));
                        self.trace_push(b'0' + (b & 7));
                    }
                }
                i += 1;
            }
            self.trace_push(b'\'');
            return;
        }
        let mut need = false;
        for (idx, &b) in word.iter().enumerate() {
            if b == b' '
                || matches!(
                    b,
                    b'!' | b'"' | b'$' | b'&' | b'\'' | b'(' | b')' | b'*' | b';' | b'<' | b'>' | b'?'
                        | b'[' | b'\\' | b']' | b'^' | b'`' | b'{' | b'|' | b'}'
                )
                || (idx == 0 && (b == b'#' || b == b'~'))
            {
                need = true;
                break;
            }
        }
        if !need {
            for &b in word {
                self.trace_push(b);
            }
            return;
        }
        self.trace_push(b'\'');
        for &b in word {
            if b == b'\'' {
                self.trace_puts(b"'\\''");
            } else {
                self.trace_push(b);
            }
        }
        self.trace_push(b'\'');
    }

    fn trace_assignment(&mut self, name: &[u8], value: &[u8]) {
        self.trace_prefix();
        self.trace_puts(name);
        self.trace_push(b'=');
        if !value.is_empty() {
            self.trace_quote(value);
        }
        self.trace_push(b'\n');
    }

    /// Queue the xtrace line(s) for one parsed command. Leading `NAME=value`
    /// words get a line each, then the command itself; `export a=1 b=2` is an
    /// assignment builtin in bash, so its assignments are traced again after
    /// the command line. An alias is not traced itself: its expansion runs as
    /// a new line and gets traced there.
    fn trace_command(&mut self, cmd: &Cmd<'_>) {
        let mut k = 0usize;
        while k < cmd.argc {
            match cmds::split_assignment(cmd.argv[k]) {
                Some((name, value)) => {
                    self.trace_assignment(name, value);
                    k += 1;
                }
                None => break,
            }
        }
        if k >= cmd.argc {
            return;
        }
        let name = cmd.argv[k];
        let aliased = match self.get_alias(name) {
            Some(v) => !v.is_empty() && !self.alias_in_flight(name),
            None => false,
        };
        if aliased {
            return;
        }
        self.trace_prefix();
        for i in k..cmd.argc {
            if i > k {
                self.trace_push(b' ');
            }
            self.trace_quote(cmd.argv[i]);
        }
        self.trace_push(b'\n');
        if name == b"export" {
            for i in k + 1..cmd.argc {
                if let Some((n, v)) = cmds::split_assignment(cmd.argv[i]) {
                    self.trace_assignment(n, v);
                }
            }
        }
    }

    /// Write queued xtrace text to `out`. Inside `$(...)` the sink is the
    /// capture buffer, so the text stays queued for the outermost statement
    /// to print instead.
    pub fn flush_trace(&mut self, out: &mut dyn Sink) {
        if self.sdepth == 0 && self.trace_len > 0 {
            let n = self.trace_len;
            out.write(&self.trace_buf[..n]);
            self.trace_len = 0;
        }
    }

    /// Run a whole command line (one logical input line). Returns the exit
    /// status of the last command.
    pub fn run_line(&mut self, line: &[u8], out: &mut dyn Sink) -> i32 {
        self.run_line_with(line, out, None)
    }

    /// Pre-scan an assembled line for an unquoted `<<DELIM` and return the
    /// delimiter. Quotes on the delimiter (`<<'EOF'`, `<<"EOF"`) are stripped
    /// like POSIX; `<<-` is accepted; only the first heredoc per line is
    /// recognised. The body itself is collected by the terminal reader
    /// (nsh console mode) via [`Shell::heredoc_push_line`].
    pub fn scan_heredoc(line: &[u8]) -> Option<([u8; 32], usize)> {
        let mut i = 0usize;
        let mut in_single = false;
        let mut in_double = false;
        while i < line.len() {
            let c = line[i];
            if in_single {
                if c == b'\'' {
                    in_single = false;
                }
                i += 1;
                continue;
            }
            if in_double {
                if c == b'"' {
                    in_double = false;
                }
                if c == b'\\' {
                    i += 1;
                }
                i += 1;
                continue;
            }
            if c == b'\'' {
                in_single = true;
                i += 1;
                continue;
            }
            if c == b'"' {
                in_double = true;
                i += 1;
                continue;
            }
            if c == b'\\' {
                i += 2;
                continue;
            }
            if c == b'<' && i + 1 < line.len() && line[i + 1] == b'<' {
                i += 2;
                if i < line.len() && line[i] == b'-' {
                    i += 1; /* <<- */
                }
                let mut delim: [u8; 32] = [0; 32];
                let mut dn = 0usize;
                let mut q = 0u8; /* 0 none, 1 single, 2 double */
                while i < line.len() {
                    let c = line[i];
                    if q == 0 {
                        if c == b'\'' {
                            q = 1;
                            i += 1;
                            continue;
                        }
                        if c == b'"' {
                            q = 2;
                            i += 1;
                            continue;
                        }
                        if c == b' '
                            || c == b'\t'
                            || c == b';'
                            || c == b'|'
                            || c == b'&'
                            || c == b'>'
                            || c == b'<'
                        {
                            break;
                        }
                    } else if (q == 1 && c == b'\'') || (q == 2 && c == b'"') {
                        q = 0;
                        i += 1;
                        continue;
                    }
                    if dn < delim.len() {
                        delim[dn] = c;
                        dn += 1;
                    }
                    i += 1;
                }
                if dn == 0 {
                    return None;
                }
                return Some((delim, dn));
            }
            i += 1;
        }
        None
    }

    /// Begin a new heredoc body (called when the terminal sees the command
    /// line carrying an unquoted `<<DELIM`).
    pub fn heredoc_reset(&mut self) {
        self.heredoc_pending = false;
        self.heredoc_len = 0;
    }

    /// Append one body line (the trailing newline is added here). Returns
    /// false when the body outgrew [`SPILL_RAM`]: the statement will be
    /// refused instead of silently truncating the program text.
    pub fn heredoc_push_line(&mut self, line: &[u8]) -> bool {
        if self.heredoc_len + line.len() + 1 > self.heredoc_buf.len() {
            return false;
        }
        self.heredoc_buf[self.heredoc_len..self.heredoc_len + line.len()]
            .copy_from_slice(line);
        self.heredoc_len += line.len();
        self.heredoc_buf[self.heredoc_len] = b'\n';
        self.heredoc_len += 1;
        self.heredoc_pending = true;
        true
    }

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
        /* A `#` at the start of a word begins a comment that runs to the end
         * of the line (see `scan::comment_start`). Cutting here means the
         * statement splitter, pipes and the tokeniser never see it: `echo a
         * # note` prints `a`, and a line that is only a comment runs nothing
         * instead of failing with "#: command not found". */
        let line = &line[..comment_start(line)];
        /* After `exit` nothing else runs: the rest of that line and every
         * later line are refused with the same status, the way a shell that
         * has exited does not come back for more input. */
        if let Some(c) = self.exit_code {
            self.last = c;
            return c;
        }
        /* Refuse malformed lines before any statement runs (see
         * scan::check_syntax): an unclosed quote, an unclosed `$(`, a leading
         * or doubled `;`, or a trailing `&&`/`||`/`|`. A shell exits 2 for a
         * syntax error and runs nothing from the line. */
        if let Some(what) = check_syntax(line) {
            out.write(b"nsh: syntax error: ");
            out.write(what.as_bytes());
            out.write(b"\n");
            self.last = 2;
            return 2;
        }
        let mut pos = 0usize;
        let len = line.len();
        let mut skip = false;
        while pos <= len {
            let (sep, next) = scan_sep(line, pos);
            let stmt = trim(&line[pos..sep]);
            let kind = sep_kind(line, sep);
            /* A statement followed by `&&` or `||` is not the final command
             * of its AND-OR list, so `set -e` does not act on its failure
             * (`false || echo rec` continues, `true && false; echo after`
             * ends the shell at `false`). `e_suppress` carries the same
             * exemption into a compound `eval` running as an exempt command. */
            let exempt = kind == 2 || kind == 3;
            let mut last_negated = false;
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
                    /* Hand the inherited stream to every statement, not just
                     * the first: `eval 'read a; read b'` (and an alias whose
                     * value has several commands) reads `b` from where `a`
                     * stopped because run_statement puts the unread tail back
                     * when the statement ends. */
                    let outer_supp = self.e_suppress;
                    self.e_suppress = outer_supp || exempt;
                    let (st, negated) = self.run_statement(stmt, out, inh.as_deref_mut());
                    self.last = st;
                    last_negated = negated;
                    self.e_suppress = outer_supp;
                }
                if let Some(c) = self.exit_code {
                    self.last = c;
                    break;
                }
                if let Some(c) = self.return_req {
                    self.last = c;
                    break;
                }
                if self.abort_line {
                    self.abort_line = false;
                    break;
                }
                if self.opt_e && !self.e_suppress && !exempt && !last_negated && self.last != 0 {
                    self.exit_code = Some(self.last);
                    break;
                }
            }
            /* Classify the separator the scan just stopped at. Passing `pos`
             * (the start of the statement that was just run) instead of `sep`
             * made every kind look like "plain `;`", so `&&` and `||` never
             * gated anything: `grep missing /nope && echo hit` printed `hit`
             * and `false || echo no` printed `no`, both sides always ran. */
            match kind {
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
        /* A command substitution runs in a subshell: assignments, unset,
         * cd and set -- inside `$(...)` must not reach the parent shell.
         * Only the option state and exit status were saved before, so
         * `x=1; y=$(x=2; echo $x)` left x=2 behind and `d=$(cd /; pwd)`
         * moved the interactive shell to `/`. Snapshot every mutable table
         * the inner line can touch and put it back on the way out. */
        let saved_vars = self.vars;
        let saved_vcount = self.vcount;
        let saved_aliases = self.aliases;
        let saved_acount = self.acount;
        let saved_cwd = self.cwd;
        let saved_cwd_len = self.cwd_len;
        let saved_pos = self.pos;
        let saved_pos_len = self.pos_len;
        let saved_pcount = self.pcount;
        /* `exit` inside $(...) ends the substitution, not the shell that is
         * expanding it: keep the status as this substitution's result and put
         * the outer shell's own exit state back afterwards. */
        let outer_exit = self.exit_code.take();
        let outer_ret = self.return_req.take();
        /* A command substitution gets its own option state: xtrace and
         * pipefail are inherited, `set -e` is not (bash's default with
         * `inherit_errexit` off: `x=$(false; echo in)` still runs), and
         * changes made inside (`set +x`, `set -e`) end with the substitution.
         * The trace prefix grows by one `+` for every enclosing $(...). */
        let saved_e = self.opt_e;
        let saved_x = self.opt_x;
        let saved_pf = self.opt_pipefail;
        let saved_u = self.opt_u;
        self.opt_e = false;
        self.trace_depth += 1;
        let mut r = self.run_line(line, out);
        if let Some(c) = self.exit_code.take() {
            r = c;
        }
        self.exit_code = outer_exit;
        self.return_req = outer_ret;
        self.vars = saved_vars;
        self.vcount = saved_vcount;
        self.aliases = saved_aliases;
        self.acount = saved_acount;
        self.cwd = saved_cwd;
        self.cwd_len = saved_cwd_len;
        self.pos = saved_pos;
        self.pos_len = saved_pos_len;
        self.pcount = saved_pcount;
        self.opt_e = saved_e;
        self.opt_x = saved_x;
        self.opt_pipefail = saved_pf;
        self.opt_u = saved_u;
        self.trace_depth -= 1;
        self.sdepth -= 1;
        r
    }

    /// Run a `split --filter=COMMAND` shell fragment in a subshell-like
    /// environment: `FILE` names the chunk, stdin is the chunk's scratch
    /// file, and variable/cwd/positional/option changes do not leak back
    /// into the parent shell. Filter exit status becomes the return value.
    pub fn run_filter_command(
        &mut self,
        line: &[u8],
        file: &[u8],
        out: &mut dyn Sink,
        stdin: &mut Stdin,
    ) -> i32 {
        if self.sdepth >= 3 {
            return -1;
        }
        self.sdepth += 1;
        let saved_vars = self.vars;
        let saved_vcount = self.vcount;
        let saved_aliases = self.aliases;
        let saved_acount = self.acount;
        let saved_cwd = self.cwd;
        let saved_cwd_len = self.cwd_len;
        let saved_pos = self.pos;
        let saved_pos_len = self.pos_len;
        let saved_pcount = self.pcount;
        let outer_exit = self.exit_code.take();
        let outer_ret = self.return_req.take();
        let saved_e = self.opt_e;
        let saved_x = self.opt_x;
        let saved_pf = self.opt_pipefail;
        let saved_u = self.opt_u;
        self.opt_e = false;
        self.set_var(b"FILE", file);
        self.trace_depth += 1;
        let mut r = self.run_line_inherit(line, out, stdin);
        if let Some(c) = self.exit_code.take() {
            r = c;
        }
        self.exit_code = outer_exit;
        self.return_req = outer_ret;
        self.vars = saved_vars;
        self.vcount = saved_vcount;
        self.aliases = saved_aliases;
        self.acount = saved_acount;
        self.cwd = saved_cwd;
        self.cwd_len = saved_cwd_len;
        self.pos = saved_pos;
        self.pos_len = saved_pos_len;
        self.pcount = saved_pcount;
        self.opt_e = saved_e;
        self.opt_x = saved_x;
        self.opt_pipefail = saved_pf;
        self.opt_u = saved_u;
        self.trace_depth -= 1;
        self.sdepth -= 1;
        r
    }

    /// Run a command on behalf of `env`: variables are expected to already
    /// carry the env-modified environment and are restored by the caller.
    /// Cwd, aliases, positional parameters and option state are isolated so
    /// `env eval 'cd /'` cannot move the outer shell; the child's `exit`
    /// status becomes this command's status without ending the outer shell.
    pub fn run_env_command(
        &mut self,
        line: &[u8],
        out: &mut dyn Sink,
        stdin: &mut Stdin,
    ) -> i32 {
        if self.sdepth >= 3 {
            return -1;
        }
        self.sdepth += 1;
        let saved_vars = self.vars;
        let saved_vcount = self.vcount;
        let saved_aliases = self.aliases;
        let saved_acount = self.acount;
        let saved_cwd = self.cwd;
        let saved_cwd_len = self.cwd_len;
        let saved_pos = self.pos;
        let saved_pos_len = self.pos_len;
        let saved_pcount = self.pcount;
        let outer_exit = self.exit_code.take();
        let outer_ret = self.return_req.take();
        self.trace_depth += 1;
        let mut r = self.run_line_inherit(line, out, stdin);
        if let Some(c) = self.exit_code.take() {
            r = c;
        }
        self.exit_code = outer_exit;
        self.return_req = outer_ret;
        self.vars = saved_vars;
        self.vcount = saved_vcount;
        self.aliases = saved_aliases;
        self.acount = saved_acount;
        self.cwd = saved_cwd;
        self.cwd_len = saved_cwd_len;
        self.pos = saved_pos;
        self.pos_len = saved_pos_len;
        self.pcount = saved_pcount;
        self.trace_depth -= 1;
        self.sdepth -= 1;
        r
    }

    /// Run one `;`-/`&&`/`||`-separated statement, which may be a pipeline of
    /// `|`-separated commands. `inh` supplies the input of the first stage
    /// when the caller already has one (alias expansion inside a pipeline).
    ///
    /// Returns the statement status and whether the pipeline carried a
    /// leading reserved word `!`: `! cmd` reports 0 for any non-zero status
    /// (and 1 for success), and a negated pipeline is exempt from `set -e`.
    fn run_statement(
        &mut self,
        stmt: &[u8],
        out: &mut dyn Sink,
        mut inh: Option<&mut Stdin>,
    ) -> (i32, bool) {
        let (stmt, negate) = strip_bang_prefix(stmt);
        let mut ranges: [(usize, usize); 8] = [(0, 0); 8];
        let n = scan_pipe(stmt, &mut ranges);
        if n == 0 {
            return (if negate { 1 } else { 0 }, negate);
        }

        // Stdin for the current stage: a descriptor for `< file` and for the
        // spill file a previous stage wrote, memory otherwise. An inherited
        // descriptor is moved in whole; closing it stays with its owner.
        let mut stdin = match inh.as_deref_mut() {
            Some(s) => s.take(),
            None => Stdin::new(),
        };
        let mut stdin_fd: Option<u64> = None;
        /* `< file` swaps the stage's stream for a command; the inherited input
         * is kept here so it can be handed back afterwards. */
        let mut saved_stdin: Option<Stdin> = None;

        /* Spill files belong to the statement whose pipeline created them:
         * a nested statement (eval, an alias value) must not clear or
         * overwrite the outer pipeline's scratch while it is still being
         * read, so park the outer pointer and restore it on the way out. */
        let saved_spill = self.spill_live;
        self.spill_live = 0;
        let (status, normal) = self.run_stages(stmt, &ranges[..n], out, &mut stdin, &mut stdin_fd, &mut saved_stdin, negate);
        if let Some(f) = stdin_fd.take() {
            fs::close(f);
        }
        self.clear_spill();
        self.spill_live = saved_spill;
        /* A single command leaves whatever it did not read in `stdin`; hand
         * that tail back so the next statement on the same inherited stream
         * (`eval 'read a; read b'`, a multi-command alias) resumes where this
         * one stopped. Pipelines end with a spent spill file, so the
         * inherited stream is not returned for them. */
        if n == 1 {
            if let Some(s) = saved_stdin.take() {
                stdin = s;
            }
            if let Some(slot) = inh.as_deref_mut() {
                *slot = stdin;
            }
        }
        (status, negate && normal)
    }

    /// The stage loop of [`Shell::run_statement`]; `stdin`, `stdin_fd` and
    /// `saved_stdin` live in the caller so the unread input can be restored
    /// after every exit path (including the early refusals).
    ///
    /// The second return value is false for expansion/parse-level refusals
    /// (arithmetic error, `${NAME:?word}`, over-long argument, `2>`), which
    /// are shell errors rather than command failures and therefore neither
    /// negated by `!` nor exempt from `set -e`.
    #[allow(clippy::too_many_arguments)]
    fn run_stages(
        &mut self,
        stmt: &[u8],
        ranges: &[(usize, usize)],
        out: &mut dyn Sink,
        stdin: &mut Stdin,
        stdin_fd: &mut Option<u64>,
        saved_stdin: &mut Option<Stdin>,
        negate: bool,
    ) -> (i32, bool) {
        let n = ranges.len();
        let mut scratch = [0u8; SCRATCH];
        let mut status = 0i32;
        /* Rightmost failing stage so far, for `set -o pipefail`. */
        let mut pipefail_status = 0i32;

        for i in 0..n {
            let seg = &stmt[ranges[i].0..ranges[i].1];
            self.last_subst = 0;
            let mut cmd = parse::parse_command(self, seg, &mut scratch);
            cmd.subst_status = self.last_subst;
            let is_last = i + 1 == n;

            /* Trace lines produced while expanding this stage's `$(...)`
             * come first (they were queued while the capture sink was in
             * hand); the stage's own line is queued below. */
            self.flush_trace(out);
            /* Errors raised inside `$(...)` were queued while the capture
             * sink was in hand; show them once the outermost command is
             * about to run, before its own output. */
            if self.sdepth == 0 {
                self.flush_pend_err(out);
            }

            /* `$((expr))` that failed to evaluate: refuse the statement with
             * status 1 and a reason instead of running the command with a
             * missing argument. Same for an unset `${NAME:?word}`. */
            if let Some(e) = self.take_arith_err() {
                if let Some(f) = stdin_fd.take() {
                    fs::close(f);
                }
                self.clear_spill();
                out.write(b"nsh: arithmetic error: ");
                out.write(e.as_bytes());
                out.write(b"\n");
                self.last = 1;
                self.abort_line = true;
                return (1, false);
            }
            if self.has_xerr() {
                if let Some(f) = stdin_fd.take() {
                    fs::close(f);
                }
                self.clear_spill();
                if self.sdepth > 0 {
                    self.defer_xerr();
                } else {
                    self.flush_pend_err(out);
                    self.write_xerr(out);
                }
                self.last = 1;
                self.abort_line = true;
                return (1, false);
            }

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
                return (1, false);
            }

            if cmd.bad_fd {
                /* `2>err.log`: stdout and stderr leave nsh through the same
                 * sink, so "only stderr to this file" cannot be done without
                 * sending stdout there too (or dropping stderr on the floor).
                 * Refuse with a reason instead of letting the descriptor
                 * number through as an operand ("echo a 2>f" used to print
                 * "a 2" and create f). */
                if let Some(f) = stdin_fd.take() {
                    fs::close(f);
                }
                self.clear_spill();
                out.write(b"nsh: stderr redirection is not supported (stderr shares stdout)\n");
                self.last = 2;
                return (2, false);
            }

            /* `set -x`: one line per leading assignment, then the command,
             * printed before redirections are opened and before the command
             * runs (a failed redirect still shows the trace line, and a
             * command that is not found is traced before its error). */
            if self.opt_x {
                self.trace_command(&cmd);
                self.flush_trace(out);
            }

            if i == 0 {
                if cmd.heredoc {
                    /* `<<EOF`: stdin is the collected body, not a path. */
                    if self.heredoc_len == 0 {
                        out.write(b"nsh: heredoc: empty body\n");
                        return (neg_status(1, negate), true);
                    }
                    let body = self.heredoc_buf;
                    *saved_stdin =
                        Some(core::mem::replace(stdin, Stdin::from_bytes(&body[..self.heredoc_len])));
                } else if let Some(path) = cmd.redir_in {
                    if self.is_dev_null(path) {
                        /* `< /dev/null` is an empty stream; the VFS has no
                         * /dev tree, so the conventional name is honoured
                         * here instead of failing to open. */
                        *saved_stdin = Some(core::mem::replace(stdin, Stdin::new()));
                    } else if path.is_empty() {
                        out.write(b"nsh: cannot open: \n");
                        return (neg_status(1, negate), true);
                    } else {
                        match self.open_input(path) {
                            Some(fd) => {
                                *saved_stdin = Some(core::mem::replace(stdin, Stdin::from_fd(fd)));
                                *stdin_fd = Some(fd);
                            }
                            None => {
                                /* A missing `< file` used to read as an empty
                                 * stream, so `wc -l < typo.txt` printed 0 without
                                 * a word instead of failing. */
                                out.write(b"nsh: cannot open: ");
                                out.write(path);
                                out.write(b"\n");
                                return (neg_status(1, negate), true);
                            }
                        }
                    }
                }
            }

            if is_last && cmd.redir_out.is_some() {
                /* Stream straight into the file. A missing target is reported
                 * here instead of being swallowed as an empty write_file. */
                if cmd.redir_out.unwrap().is_empty() {
                    out.write(b"nsh: redirect: cannot open \n");
                    return (neg_status(1, negate), true);
                }
                let mut abs = [0u8; PATH_MAX];
                let an = self.abs_path(cmd.redir_out.unwrap(), &mut abs);
                if an == 0 {
                    out.write(b"nsh: redirect: path too long\n");
                    return (neg_status(1, negate), true);
                }
                let ap = to_str(&abs[..an]);
                if ap == "/dev/null" {
                    /* `>/dev/null` discards the output (see NullSink). */
                    let mut null = NullSink;
                    status = cmds::run(self, &cmd, stdin, &mut null);
                } else {
                /* `>` empties the target through O_TRUNC inside open(). It
                 * used to unlink first and create afterwards, so a full disk
                 * (or a failure in between) left the user with no file at all
                 * where a shell with truncate leaves an empty one. */
                let flags = fs::O_WRONLY | fs::O_CREAT
                    | if cmd.append { fs::O_APPEND } else { fs::O_TRUNC };
                match fs::openat(fs::AT_FDCWD, ap, flags) {
                    Err(_) => {
                        out.write(b"nsh: redirect: cannot open ");
                        out.write(ap.as_bytes());
                        out.write(b"\n");
                        return (neg_status(1, negate), true);
                    }
                    Ok(fd) => {
                        let mut fsink = FileSink::new(fd);
                        status = cmds::run(self, &cmd, stdin, &mut fsink);
                        fs::close(fd);
                        if !fsink.ok() {
                            out.write(b"nsh: redirect: write failed\n");
                            status = 1;
                        }
                    }
                }
                }
            } else if is_last {
                status = cmds::run(self, &cmd, stdin, out);
            } else {
                /* Middle stage: spill so the next one is not limited to a
                 * 4 KiB window. If no scratch file can be created the stage
                 * still runs into memory, and the cut is reported instead of
                 * being passed on as if the stream had ended there. */
                let (fd, at) = self.open_spill();
                let mut sink = SpillSink::new(fd);
                status = cmds::run(self, &cmd, stdin, &mut sink);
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
                        *stdin = Stdin::from_pipe_fd(f);
                        *stdin_fd = Some(f);
                        self.keep_spill(at);
                    }
                } else {
                    if sink.cut() {
                        out.write(b"nsh: pipe: output truncated at 4096 bytes\n");
                    }
                    *stdin = Stdin::from_bytes(sink.bytes());
                }
            }
            if status != 0 {
                pipefail_status = status;
            }
        }
        let raw = if self.opt_pipefail && n > 1 && pipefail_status != 0 {
            pipefail_status
        } else {
            status
        };
        (neg_status(raw, negate), true)
    }

    /// True when `path` names the null device (`/dev/null`, or `~`-relative to
    /// it). The shell answers it itself because the VFS has no /dev tree.
    fn is_dev_null(&self, path: &[u8]) -> bool {
        let mut abs = [0u8; PATH_MAX];
        let n = self.abs_path(path, &mut abs);
        n == b"/dev/null".len() && &abs[..n] == b"/dev/null"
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

        let flags = fs::O_WRONLY | fs::O_CREAT
            | if append { fs::O_APPEND } else { fs::O_TRUNC };
        let Ok(fd) = fs::openat(fs::AT_FDCWD, ap, flags) else {
            return false;
        };
        let ok = fs::write_all(fd, data);
        fs::close(fd);
        ok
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

