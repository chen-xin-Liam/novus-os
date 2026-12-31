//! Built-in commands for `nsh`.
//!
//! Every builtin matches the signature `fn(&mut Shell, &Cmd, &mut Stdin, &mut dyn
//! Sink) -> i32`, so they can read their arguments out of the parsed [`Cmd`],
//! read their standard input in chunks, and write to the active [`Sink`]
//! (terminal or a capture buffer). External commands are resolved through
//! `sinfo::spawn_name` by [`run`]; there is no exec, so a builtin that needs
//! another program simply runs it as a nested pipeline stage.

use super::{to_str, Cmd, MAX_ARGS, PATH_MAX, Shell, Sink, Stdin};
use super::update::cmd_update;
use super::search::{cmd_find, cmd_grep};
use crate::fs;
use crate::sinfo;
use crate::sys;

/* ---- output helpers ---------------------------------------------------- */

fn puts(out: &mut dyn Sink, s: &str) {
    out.write(s.as_bytes());
}

fn putb(out: &mut dyn Sink, b: &[u8]) {
    out.write(b);
}

fn putc(out: &mut dyn Sink, c: u8) {
    out.write(&[c]);
}

fn put_dec(out: &mut dyn Sink, mut v: u64) {
    if v == 0 {
        putc(out, b'0');
        return;
    }
    let mut tmp = [0u8; 20];
    let mut n = 0;
    while v > 0 && n < 20 {
        tmp[n] = b'0' + (v % 10) as u8;
        v /= 10;
        n += 1;
    }
    while n > 0 {
        n -= 1;
        putc(out, tmp[n]);
    }
}

fn put_size(out: &mut dyn Sink, bytes: u64, human: bool) {
    if human {
        if bytes >= 1024 * 1024 {
            put_dec(out, bytes / (1024 * 1024));
            putc(out, b'M');
        } else if bytes >= 1024 {
            put_dec(out, bytes / 1024);
            putc(out, b'K');
        } else {
            put_dec(out, bytes);
        }
    } else {
        put_dec(out, bytes);
    }
}

fn starts_with(hay: &[u8], prefix: &[u8]) -> bool {
    hay.len() >= prefix.len() && &hay[..prefix.len()] == prefix
}

fn ends_with(hay: &[u8], suffix: &[u8]) -> bool {
    hay.len() >= suffix.len() && &hay[hay.len() - suffix.len()..] == suffix
}

/// Join `parent` and `name` into `out` (inserting `/`), returning the length.
fn join_path(parent: &[u8], name: &[u8], out: &mut [u8]) -> usize {
    let mut n = 0;
    for &b in parent.iter() {
        if n < out.len() {
            out[n] = b;
            n += 1;
        }
    }
    if n > 0 && n < out.len() && out[n - 1] != b'/' {
        out[n] = b'/';
        n += 1;
    }
    for &b in name.iter() {
        if n < out.len() {
            out[n] = b;
            n += 1;
        }
    }
    n
}

/// The applications `spawn_name` can start, in the kernel's own table order
/// (`kernel/apps.c`). This list had drifted: `browser`, `hello`, `imgview`,
/// `oobe` and `dwm` were registered and runnable, yet `which browser` said
/// "not found" and Tab never offered them, because only the first nine rows
/// were copied here. Keep it in step with `g_apps`.
const KNOWN_APPS: &[&str] = &[
    "fileman", "taskman", "settings", "netman", "session", "setup", "nsh", "devmgmt", "novusd",
    "dwm", "hello", "imgview", "oobe", "browser",
    /* 应用套件：与 g_apps 表尾保持同步。 */
    "calc", "notepad", "paint", "charmap", "fontview", "clock", "perfmon", "eventvwr",
    "resmon", "services", "regedit", "diskmgmt", "cleandisk", "cmd", "control", "winver",
    "taskbar",
];

/// Where the kernel seeds those applications (`kernel/sysapps.h`): one NUC
/// file per row of the table, on a root that is writable.
const SYSAPP_DIR: &str = "/Novus/bin";
const SYSAPP_EXT: &str = ".nuc";

type Bfn = fn(&mut Shell, &Cmd, &mut Stdin, &mut dyn Sink) -> i32;

fn is_builtin(name: &[u8]) -> bool {
    BUILTINS.iter().any(|(n, _)| n.as_bytes() == name)
}

/// Visit every word that can start a command line: the built-ins, then the
/// applications the shell can spawn from `/bin`. Tab completion in the
/// terminal walks this list instead of keeping a second hand-written copy,
/// which is how `help` and the dispatcher once drifted apart.
pub fn each_command(mut f: impl FnMut(&str)) {
    for (n, _) in BUILTINS.iter() {
        f(n);
    }
    for a in KNOWN_APPS.iter() {
        f(a);
    }
}

fn lookup_builtin(name: &[u8]) -> Option<Bfn> {
    for (n, f) in BUILTINS.iter() {
        if n.as_bytes() == name {
            return Some(*f);
        }
    }
    None
}

/* ---- builtins ---------------------------------------------------------- */

/* One directory's entries, printed while walking instead of collected into a
 * fixed 64-slot table: any directory with more than 64 entries used to list
 * silently short, which makes an install see only part of its directory. The
 * descriptor is closed before returning so the recursive walk below starts
 * each level with the whole fd table free. */
fn ls_list(out: &mut dyn Sink, shown: &str, abs: &[u8], all: bool, long: bool,
           human: bool, status: &mut i32) {
    let fd = match fs::opendir(shown) {
        Some(fd) => fd,
        None => {
            puts(out, "ls: ");
            putb(out, abs);
            puts(out, ": cannot open\n");
            *status = 1;
            return;
        }
    };
    while let Some(Some(e)) = fs::readdir(fd) {
        let nm = e.name();
        if !all && nm.as_bytes().first() == Some(&b'.') {
            continue;
        }
        if long {
            putc(out, if e.mode == fs::MODE_DIR { b'd' } else { b'-' });
            putc(out, b' ');
            let mut full = [0u8; PATH_MAX];
            let fl = join_path(abs, nm.as_bytes(), &mut full);
            let sz = fs::stat(to_str(&full[..fl]))
                .map(|s| s.size as u64)
                .unwrap_or(0);
            put_size(out, sz, human);
            putc(out, b' ');
            putb(out, nm.as_bytes());
            putc(out, b'\n');
        } else {
            putb(out, nm.as_bytes());
            putc(out, b' ');
        }
    }
    fs::close(fd);
    if !long {
        putc(out, b'\n');
    }
}

/* How far -R descends. Every level holds one directory descriptor while it
 * walks its children, and the fd table has 16 slots, so the cap is what keeps
 * the descent from running the table dry. A deeper tree is reported instead
 * of quietly cut. */
const LS_DEPTH_MAX: usize = 6;

/* Descend into every child directory of `abs`. The parent descriptor stays
 * open for the walk (readdir has no seek, so a second pass over the directory
 * would be the only alternative) and recursion reuses the same function one
 * level down. Dot entries are never followed: "." would make the walk stand
 * still and ".." would climb back into the parent it came from. */
fn ls_walk(out: &mut dyn Sink, shown: &str, abs: &[u8], disp: &[u8], all: bool,
           long: bool, human: bool, depth: usize, status: &mut i32) {
    if depth >= LS_DEPTH_MAX {
        puts(out, "ls: ");
        putb(out, disp);
        puts(out, ": too deep, -R stops here\n");
        *status = 1;
        return;
    }
    let fd = match fs::opendir(shown) {
        Some(fd) => fd,
        None => {
            puts(out, "ls: ");
            putb(out, disp);
            puts(out, ": cannot open\n");
            *status = 1;
            return;
        }
    };
    loop {
        let e = match fs::readdir(fd) {
            Some(Some(e)) => e,
            _ => break,
        };
        let nm = e.name();
        let nb = nm.as_bytes();
        if e.mode != fs::MODE_DIR || nb == b"." || nb == b".." {
            continue;
        }
        let mut full = [0u8; PATH_MAX];
        let fl = join_path(abs, nb, &mut full);
        if fl == 0 || fl >= PATH_MAX {
            puts(out, "ls: ");
            putb(out, abs);
            puts(out, ": path too long to recurse\n");
            *status = 1;
            continue;
        }
        /* Headers keep the operand's own spelling (`x/y:`), the way any
         * other ls prints them; the absolute path is only what opendir and
         * stat are given. A run that mixed the two spellings made the same
         * tree look like two different trees. */
        let mut dfull = [0u8; PATH_MAX];
        let mut dl = disp.len();
        let mut dok = true;
        if dl > 0 {
            if dl + 1 > PATH_MAX {
                dok = false;
            } else {
                dfull[..dl].copy_from_slice(disp);
                if disp[dl - 1] != b'/' {
                    dfull[dl] = b'/';
                    dl += 1;
                }
            }
        }
        if dok {
            if dl + nb.len() > PATH_MAX {
                dok = false;
            } else {
                dfull[dl..dl + nb.len()].copy_from_slice(nb);
                dl += nb.len();
            }
        }
        let dpath: &[u8] = if dok { &dfull[..dl] } else { nb };
        putc(out, b'\n');
        putb(out, dpath);
        puts(out, ":\n");
        ls_list(out, to_str(&full[..fl]), &full[..fl], all, long, human, status);
        ls_walk(out, to_str(&full[..fl]), &full[..fl], dpath, all, long, human,
                depth + 1, status);
    }
    fs::close(fd);
}

fn cmd_ls(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut long = false;
    let mut all = false;
    let mut human = false;
    let mut recursive = false;
    let mut paths: [&[u8]; MAX_ARGS] = [&[]; MAX_ARGS];
    let mut pc = 0;
    let mut opts_done = false;
    for k in 1..cmd.argc {
        let a = cmd.argv[k];
        if !opts_done && a == b"--" {
            opts_done = true;
        } else if !opts_done && a.len() > 1 && a[0] == b'-' {
            if a == b"--all" {
                all = true;
                continue;
            }
            if a == b"--human-readable" {
                human = true;
                continue;
            }
            if a.starts_with(b"--") {
                puts(out, "ls: unrecognized option '");
                putb(out, a);
                puts(out, "'\n");
                return 1;
            }
            for &f in &a[1..] {
                match f {
                    b'l' => long = true,
                    b'a' => all = true,
                    b'h' => human = true,
                    b'R' => recursive = true,
                    _ => {
                        /* Silently dropping an unknown switch is worse than
                         * refusing it: `ls -R` listed only the top level and
                         * exited 0, so anything that asked for a recursive
                         * listing got one directory and believed it had the
                         * tree. A dashed option after `--` is a file name and
                         * is handled by the branch below. */
                        puts(out, "ls: invalid option -- '");
                        putc(out, f);
                        puts(out, "'\n");
                        return 1;
                    }
                }
            }
        } else if pc < MAX_ARGS {
            paths[pc] = a;
            pc += 1;
        }
    }
    if pc == 0 {
        paths[0] = b".";
        pc = 1;
    }
    let mut status = 0;
    for pi in 0..pc {
        let mut abs = [0u8; PATH_MAX];
        let n = shell.abs_path(paths[pi], &mut abs);
        if n == 0 {
            puts(out, "ls: ");
            putb(out, paths[pi]);
            puts(out, ": path too long\n");
            status = 1;
            continue;
        }
        let ap = to_str(&abs[..n]);
        if fs::stat_code(ap) == fs::ERR_DENIED {
            puts(out, "ls: ");
            putb(out, paths[pi]);
            puts(out, ": permission denied (no session)\n");
            status = 1;
            continue;
        }
        match fs::stat(ap) {
            None => {
                puts(out, "ls: ");
                putb(out, paths[pi]);
                puts(out, ": no such file or directory\n");
                status = 1;
            }
            Some(st) => {
                if st.mode == fs::MODE_DIR {
                    /* -R needs a header per directory, and so does any run
                     * with more than one operand: without it the second
                     * tree's entries look like the first one's. */
                    if pc > 1 || recursive {
                        putb(out, paths[pi]);
                        puts(out, ":\n");
                    }
                    ls_list(out, ap, &abs[..n], all, long, human, &mut status);
                    if recursive {
                        ls_walk(out, ap, &abs[..n], paths[pi], all, long, human, 0,
                                &mut status);
                    }
                } else {
                    if long {
                        putc(out, b'-');
                        putc(out, b' ');
                        put_size(out, st.size, human);
                        putc(out, b' ');
                        putb(out, paths[pi]);
                        putc(out, b'\n');
                    } else {
                        putb(out, paths[pi]);
                        putc(out, b'\n');
                    }
                }
            }
        }
    }
    status
}

fn cmd_cd(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    /* Operands and switches. The command used to read argv[1] and nothing
     * else, so `cd -` looked for a directory literally named "-" (the shell
     * never recorded OLDPWD at all) and `cd /a /b` silently went to /a and
     * exited 0, which is how a script that mis-quoted a path ended up in the
     * wrong directory believing it had failed. -L/-P are the logical versus
     * physical spelling of the same normalized path here, so they are
     * accepted and do nothing; anything else aborts the command. */
    let mut operand: Option<&[u8]> = None;
    let mut extra = 0usize;
    let mut dash = false;
    let mut opts_done = false;
    for k in 1..cmd.argc {
        let a = cmd.argv[k];
        if !opts_done && a == b"--" {
            opts_done = true;
        } else if !opts_done && a == b"-" {
            dash = true;
        } else if !opts_done && a.len() > 1 && a[0] == b'-' {
            if a.starts_with(b"--") {
                puts(out, "cd: unrecognized option '");
                putb(out, a);
                puts(out, "'\n");
                return 1;
            }
            for &f in &a[1..] {
                match f {
                    b'L' | b'P' => {}
                    _ => {
                        puts(out, "cd: invalid option -- '");
                        putc(out, f);
                        puts(out, "'\n");
                        return 1;
                    }
                }
            }
        } else if operand.is_none() {
            operand = Some(a);
        } else {
            extra += 1;
        }
    }
    if extra > 0 || (dash && operand.is_some()) {
        puts(out, "cd: too many arguments\n");
        return 1;
    }
    /* `cd -` returns to OLDPWD and names the directory it landed in, which is
     * what makes `cd -` usable when the two paths look alike. */
    let mut back = [0u8; PATH_MAX];
    let back_len;
    let target: &[u8] = if dash {
        match shell.get_var(b"OLDPWD") {
            Some(v) => {
                back_len = v.len().min(PATH_MAX);
                back[..back_len].copy_from_slice(&v[..back_len]);
                &back[..back_len]
            }
            None => {
                puts(out, "cd: OLDPWD not set\n");
                return 1;
            }
        }
    } else if let Some(t) = operand {
        t
    } else {
        shell.get_var(b"HOME").unwrap_or(b"/Users/alice")
    };
    let mut abs = [0u8; PATH_MAX];
    let n = shell.abs_path(target, &mut abs);
    if n == 0 {
        puts(out, "cd: path too long\n");
        return 1;
    }
    let ap = to_str(&abs[..n]);
    if fs::stat_code(ap) == fs::ERR_DENIED {
        puts(out, "cd: permission denied: ");
        putb(out, target);
        puts(out, " (no session)\n");
        return 1;
    }
    match fs::stat(ap) {
        Some(st) if st.mode == fs::MODE_DIR => {
            let mut prev = [0u8; PATH_MAX];
            let prev_len = shell.cwd_len;
            prev[..prev_len].copy_from_slice(&shell.cwd[..prev_len]);
            shell.cwd[..n].copy_from_slice(&abs[..n]);
            shell.cwd_len = n;
            shell.set_var(b"OLDPWD", &prev[..prev_len]);
            shell.set_var(b"PWD", &abs[..n]);
            if dash {
                putb(out, &abs[..n]);
                putc(out, b'\n');
            }
            0
        }
        Some(_) => {
            puts(out, "cd: not a directory: ");
            putb(out, target);
            putc(out, b'\n');
            1
        }
        None => {
            puts(out, "cd: no such file or directory: ");
            putb(out, target);
            putc(out, b'\n');
            1
        }
    }
}

fn cmd_pwd(_shell: &mut Shell, _cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    // The cwd lives in the shell; pwd reads it through the accessor.
    puts(out, to_str(&_shell.cwd[.._shell.cwd_len]));
    putc(out, b'\n');
    0
}

fn cmd_cat(shell: &mut Shell, cmd: &Cmd, stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    if cmd.argc <= 1 {
        /* Read the stream in chunks: a `cat < big.txt` or `... | cat` used to
         * receive one 4 KiB slice and stop there. */
        let mut buf = [0u8; fs::IO_MAX];
        loop {
            let r = stdin.read(&mut buf);
            if r == 0 {
                break;
            }
            out.write(&buf[..r]);
        }
        return 0;
    }
    let mut status = 0;
    for k in 1..cmd.argc {
        let a = cmd.argv[k];
        let mut absp = [0u8; PATH_MAX];
        let an = shell.abs_path(a, &mut absp);
        let ap = to_str(&absp[..an]);
        /* Stream instead of handing the whole file to one 4 KiB buffer: `cat`
         * printed only the first block of anything larger, and `cat big >
         * copy` therefore produced a truncated copy while claiming success.
         * A file that exists but is empty is not "no such file" either. */
        /* A directory opens fine on this VFS - only the reads fail - so
         * `cat /temp` used to dribble out "cat: /temp: read error" with status
         * 1, which reads as a damaged volume rather than a wrong operand. Ask
         * stat first and say what the operand actually is. */
        if let Some(st) = fs::stat(ap) {
            if st.mode == fs::MODE_DIR {
                puts(out, "cat: ");
                putb(out, a);
                puts(out, ": is a directory\n");
                status = 1;
                continue;
            }
        }
        let fd = match fs::open(ap, false) {
            Some(f) => f,
            None => {
                puts(out, "cat: ");
                putb(out, a);
                puts(out, ": no such file\n");
                status = 1;
                continue;
            }
        };
        let mut buf = [0u8; fs::IO_MAX];
        loop {
            let r = fs::read(fd, &mut buf);
            if r < 0 {
                fs::close(fd);
                puts(out, "cat: ");
                putb(out, a);
                puts(out, ": read error\n");
                status = 1;
                break;
            }
            if r == 0 {
                break;
            }
            out.write(&buf[..r as usize]);
        }
        fs::close(fd);
    }
    status
}

/* Write one `echo -e` argument, interpreting the backslash escapes bash's
 * builtin understands. Returns true when `\c` was seen: that stops everything,
 * including the trailing newline, exactly like bash.
 *
 * Unknown escapes are copied through with their backslash (`\q` stays `\q`),
 * because a path or a regular expression on the command line must survive
 * `echo -e` unchanged - bash does the same and scripts rely on it. */
fn echo_escaped(out: &mut dyn Sink, a: &[u8]) -> bool {
    let mut i = 0usize;
    while i < a.len() {
        if a[i] != b'\\' || i + 1 >= a.len() {
            putc(out, a[i]);
            i += 1;
            continue;
        }
        let c = a[i + 1];
        i += 2;
        match c {
            b'n' => putc(out, b'\n'),
            b't' => putc(out, b'\t'),
            b'r' => putc(out, b'\r'),
            b'a' => putc(out, 0x07),
            b'b' => putc(out, 0x08),
            b'e' => putc(out, 0x1b),
            b'\\' => putc(out, b'\\'),
            b'c' => return true,
            /* `\0NNN`: up to three octal digits after the zero, as in bash.
             * No digits at all still emits the NUL byte. */
            b'0' => {
                let mut val: u32 = 0;
                let mut digits = 0;
                while digits < 3 && i < a.len() && (b'0'..=b'7').contains(&a[i]) {
                    val = val * 8 + (a[i] - b'0') as u32;
                    i += 1;
                    digits += 1;
                }
                putc(out, (val & 0xff) as u8);
            }
            _ => {
                putc(out, b'\\');
                putc(out, c);
            }
        }
    }
    false
}

fn cmd_echo(_shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    /* Leading flags only, as in every POSIX shell, and `--` ends the option
     * scan. The flag used to be recognised anywhere in the argument list, so
     * `echo a -n` printed "a" with no newline and silently lost the "-n":
     * redirected into a file it welded itself onto the previous line, and
     * `echo done $x -n` looked like it had printed "-n". Any later `-n` is
     * ordinary text now, exactly like `echo a -- -n`.
     *
     * `-e` and bundled forms (`-ne`, `-en`) were missing altogether: they fell
     * into the operand list and came out as the literal text "-e", so
     * `echo -e 'a\tb'` printed the two characters backslash-t and every script
     * that used a tab or a newline in a message got the raw escape instead.
     * An unknown letter after the dash is still ordinary text, not a silent
     * flag, so `echo -x` keeps printing "-x". */
    let mut start = 1;
    let mut nflag = false;
    let mut eflag = false;
    while start < cmd.argc && cmd.argv[start].len() > 1 && cmd.argv[start][0] == b'-' {
        let a = cmd.argv[start];
        if a == b"--" {
            start += 1;
            break;
        }
        let mut ok = true;
        for &f in &a[1..] {
            match f {
                b'n' => nflag = true,
                b'e' => eflag = true,
                _ => {
                    ok = false;
                    break;
                }
            }
        }
        if !ok {
            break;
        }
        start += 1;
    }
    let mut first = true;
    let mut stop = false;
    for k in start..cmd.argc {
        let a = cmd.argv[k];
        if !first {
            putc(out, b' ');
        }
        if eflag {
            stop = echo_escaped(out, a);
        } else {
            putb(out, a);
        }
        first = false;
        if stop {
            /* `\c` suppresses the rest of the line and the newline too. */
            return 0;
        }
    }
    if !nflag {
        putc(out, b'\n');
    }
    0
}

fn mkdir_one(_shell: &Shell, ap: &str) -> bool {
    fs::mkdir(ap)
}

fn cmd_mkdir(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    /* Only the exact word "-p" was recognized, so the very common `mkdir -pv
     * a/b` (and `-pm`, and `--parents`) fell through to the operand list and
     * created a directory literally named "-pv" in the current directory
     * before failing on the real path. Bundled flags are split here and an
     * unknown switch aborts the command instead of becoming a file name. */
    let mut parents = false;
    let mut verbose = false;
    let mut paths: [&[u8]; MAX_ARGS] = [&[]; MAX_ARGS];
    let mut pc = 0;
    let mut opts_done = false;
    for k in 1..cmd.argc {
        let a = cmd.argv[k];
        if !opts_done && a == b"--" {
            opts_done = true;
        } else if !opts_done && a.len() > 1 && a[0] == b'-' {
            if a == b"--parents" {
                parents = true;
                continue;
            }
            if a == b"--verbose" {
                verbose = true;
                continue;
            }
            if a.starts_with(b"--") {
                puts(out, "mkdir: unrecognized option '");
                putb(out, a);
                puts(out, "'\n");
                return 1;
            }
            for &f in &a[1..] {
                match f {
                    b'p' => parents = true,
                    b'v' => verbose = true,
                    _ => {
                        puts(out, "mkdir: invalid option -- '");
                        putc(out, f);
                        puts(out, "'\n");
                        return 1;
                    }
                }
            }
        } else if pc < MAX_ARGS {
            paths[pc] = a;
            pc += 1;
        }
    }
    /* No operand used to run the loop zero times and return 0, so `mkdir`
     * with an expanded-to-nothing variable reported success and the installer
     * that trusted it wrote into a directory that was never created. */
    if pc == 0 {
        puts(out, "mkdir: missing operand\n");
        return 1;
    }
    let mut status = 0;
    for pi in 0..pc {
        let mut abs = [0u8; PATH_MAX];
        let n = shell.abs_path(paths[pi], &mut abs);
        if n == 0 {
            puts(out, "mkdir: path too long\n");
            status = 1;
            continue;
        }
        let ap = to_str(&abs[..n]);
        if parents {
            // Walk components, creating each that is missing.
            let mut acc = [0u8; PATH_MAX];
            let mut acc_len = 0usize;
            let mut failed = false;
            if abs[0] == b'/' {
                acc[0] = b'/';
                acc_len = 1;
            }
            let mut i = if abs[0] == b'/' { 1 } else { 0 };
            while i <= n {
                let mut j = i;
                while j < n && abs[j] != b'/' {
                    j += 1;
                }
                if j > i {
                    if acc_len > 0 && acc_len < PATH_MAX && acc[acc_len - 1] != b'/' {
                        acc[acc_len] = b'/';
                        acc_len += 1;
                    }
                    let mut k = i;
                    while k < j && acc_len < PATH_MAX {
                        acc[acc_len] = abs[k];
                        acc_len += 1;
                        k += 1;
                    }
                    let cur = to_str(&acc[..acc_len]);
                    if fs::stat(cur).is_none() {
                        if !mkdir_one(shell, cur) {
                            puts(out, "mkdir: cannot create directory: ");
                            putb(out, paths[pi]);
                            putc(out, b'\n');
                            status = 1;
                            failed = true;
                            break;
                        }
                        if verbose {
                            puts(out, "mkdir: created directory '");
                            putb(out, cur.as_bytes());
                            puts(out, "'\n");
                        }
                    }
                }
                i = j + 1;
            }
            /* Every component either existed or was just created, yet the
             * target may still not be a directory: `mkdir -p f` and
             * `mkdir -p f/x` both walk over a regular file at `f` and "succeed"
             * doing nothing (the second one then fails on its own). GNU reports
             * "File exists" and exits 1, and so must this: an installer that
             * mistook that for a created directory writes into a file path. */
            if !failed {
                let made = fs::stat(ap).map(|s| s.mode == fs::MODE_DIR).unwrap_or(false);
                if !made {
                    puts(out, "mkdir: cannot create directory: ");
                    putb(out, paths[pi]);
                    puts(out, ": file exists\n");
                    status = 1;
                }
            }
        } else {
            if !fs::stat(ap).is_none() {
                puts(out, "mkdir: cannot create directory: ");
                putb(out, paths[pi]);
                puts(out, ": file exists\n");
                status = 1;
            } else if !mkdir_one(shell, ap) {
                puts(out, "mkdir: cannot create directory: ");
                putb(out, paths[pi]);
                putc(out, b'\n');
                status = 1;
            } else if verbose {
                puts(out, "mkdir: created directory '");
                putb(out, paths[pi]);
                puts(out, "'\n");
            }
        }
    }
    status
}

/* One entry of a directory, fetched without keeping the listing open.
 *
 * The kernel gives a task sixteen descriptors in total (TASK_FD_MAX in
 * kernel/sched.h; 0..2 are stdio), and `readdir` starts again at entry zero
 * on a fresh descriptor. A recursive walk that holds its parent open across
 * the subtree therefore runs out of descriptors around depth thirteen and
 * everything below that point silently disappears: `tree` still exited 0,
 * `cp -r` reported success while skipping deep directories, and `rm -r` left
 * them behind. Asking for "entry number N" one at a time keeps exactly one
 * descriptor alive, and costs no more than before, because every `readdir`
 * already rescans the directory from the top to honour its skip index. */
pub(super) enum DirPick {
    Entry(fs::DirEntry),
    End,
    Unopenable,
    Unreadable,
}

pub(super) fn dir_entry_at(ap: &str, index: usize) -> DirPick {
    let Some(fd) = fs::opendir(ap) else {
        return DirPick::Unopenable;
    };
    let mut seen = 0usize;
    let mut pick = DirPick::End;
    loop {
        match fs::readdir(fd) {
            Some(Some(e)) => {
                if seen == index {
                    pick = DirPick::Entry(e);
                    break;
                }
                seen += 1;
            }
            Some(None) => break,
            None => {
                pick = DirPick::Unreadable;
                break;
            }
        }
    }
    fs::close(fd);
    pick
}

fn dir_error(out: &mut dyn Sink, cmd: &str, path: &[u8], what: &str) {
    puts(out, cmd);
    puts(out, ": ");
    putb(out, path);
    puts(out, ": ");
    puts(out, what);
    putc(out, b'\n');
}

/* Back ends hand out the synthetic `.` and `..` entries, and a recursive walk
 * that descends into them never reaches the bottom: `.` re-opens the
 * directory it came from (bounded only by the depth guard), `..` walks back
 * up and re-enters the subtree. `find` has always filtered them; the walkers
 * below did not, and the old descriptor-starved code hid the damage by
 * running out of descriptors a few levels in. */
fn is_dot_entry(name: &str) -> bool {
    name == "." || name == ".."
}

/* `prog` names the command in every message: `rm` deletes, and `mv` runs the
 * same walk to drop a source it has already copied to another mount. */
fn remove_recursive(
    prog: &str,
    shell: &Shell,
    ap: &str,
    path: &[u8],
    out: &mut dyn Sink,
    status: &mut i32,
    verbose: bool,
) {
    match fs::stat(ap) {
        None => {
            puts(out, prog);
            puts(out, ": cannot remove: ");
            putb(out, path);
            puts(out, ": no such file or directory\n");
            *status = 1;
        }
        Some(st) if st.mode == fs::MODE_DIR => {
            /* Step over the synthetic `.`/`..` at the head of the listing,
             * then take the first real entry until the directory is empty:
             * removing a child shifts the rest down, so an advancing index
             * would skip every other one. */
            let mut base = 0usize;
            while let DirPick::Entry(e) = dir_entry_at(ap, base) {
                if !is_dot_entry(e.name()) {
                    break;
                }
                base += 1;
            }
            loop {
                let e = match dir_entry_at(ap, base) {
                    DirPick::Entry(e) => e,
                    DirPick::End => break,
                    DirPick::Unopenable => {
                        dir_error(out, prog, path, "cannot open directory");
                        *status = 1;
                        return;
                    }
                    DirPick::Unreadable => {
                        dir_error(out, prog, path, "cannot read directory");
                        *status = 1;
                        return;
                    }
                };
                let nm = e.name();
                let mut child = [0u8; PATH_MAX];
                let cl = join_path(path, nm.as_bytes(), &mut child);
                let mut cab = [0u8; PATH_MAX];
                let cn = shell.abs_path(&child[..cl], &mut cab);
                let cap = to_str(&cab[..cn]);
                remove_recursive(prog, shell, cap, &child[..cl], out, status, verbose);
                /* Nothing came off: another pass would spin on the same
                 * entry forever. */
                if let DirPick::Entry(next) = dir_entry_at(ap, base) {
                    if next.name() == nm {
                        dir_error(out, prog, &child[..cl], "cannot remove");
                        *status = 1;
                        return;
                    }
                }
            }
            if fs::unlink(ap) {
                if verbose {
                    puts(out, "removed directory '");
                    putb(out, path);
                    puts(out, "'\n");
                }
            } else if *status == 0 {
                puts(out, prog);
                puts(out, ": cannot remove directory: ");
                putb(out, path);
                putc(out, b'\n');
                *status = 1;
            }
        }
        Some(_) => {
            if fs::unlink(ap) {
                if verbose {
                    puts(out, "removed '");
                    putb(out, path);
                    puts(out, "'\n");
                }
            } else {
                puts(out, prog);
                puts(out, ": cannot remove: ");
                putb(out, path);
                putc(out, b'\n');
                *status = 1;
            }
        }
    }
}

fn cmd_rm(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut recursive = false;
    let mut force = false;
    /* `rm -d empty` / `rm -v gone` / `rm --dir` / `rm --verbose` used to be
     * rejected as invalid or unrecognised options, so a clean-up script that
     * asked for the GNU spelling got exit 1 and left the directory standing -
     * and nobody could see what a batch removal had actually touched. Both
     * switches are what coreutils documents: `-d` removes empty directories
     * (the rmdir action), `-v` names each path it removes, on stdout. */
    let mut dir_ok = false;
    let mut verbose = false;
    let mut paths: [&[u8]; MAX_ARGS] = [&[]; MAX_ARGS];
    let mut pc = 0;
    let mut opts_done = false;
    for k in 1..cmd.argc {
        let a = cmd.argv[k];
        if !opts_done && a == b"--" {
            opts_done = true;
        } else if !opts_done && a.len() > 1 && a[0] == b'-' {
            if a == b"--recursive" {
                recursive = true;
                continue;
            }
            if a == b"--force" {
                force = true;
                continue;
            }
            if a == b"--dir" {
                dir_ok = true;
                continue;
            }
            if a == b"--verbose" {
                verbose = true;
                continue;
            }
            if a.starts_with(b"--") {
                /* Every unanswered switch used to be dropped and the removal
                 * went ahead anyway: `rm -i x` deleted without asking,
                 * `rm -R d` (meant recursive) exited 0 having removed
                 * nothing, and `rm --dry-run d` picked the 'r' out of the
                 * word and really deleted the tree. Anything this shell does
                 * not implement must abort the whole command. */
                puts(out, "rm: unrecognized option '");
                putb(out, a);
                puts(out, "'\n");
                return 1;
            }
            for &f in &a[1..] {
                match f {
                    b'r' | b'R' => recursive = true,
                    b'f' => force = true,
                    b'd' => dir_ok = true,
                    b'v' => verbose = true,
                    _ => {
                        puts(out, "rm: invalid option -- '");
                        putc(out, f);
                        puts(out, "'\n");
                        return 1;
                    }
                }
            }
        } else if pc < MAX_ARGS {
            paths[pc] = a;
            pc += 1;
        }
    }
    /* A bare `rm` answered nothing: with no operand the loop below ran zero
     * times and the command exited 0, so a script whose variable expanded
     * empty believed it had deleted something. POSIX singles this case out:
     * without -f it is an error, with -f it stays silent and successful. */
    if pc == 0 {
        if force {
            return 0;
        }
        puts(out, "rm: missing operand\n");
        return 1;
    }
    let mut status = 0;
    for pi in 0..pc {
        let mut abs = [0u8; PATH_MAX];
        let n = shell.abs_path(paths[pi], &mut abs);
        if n == 0 {
            if !force {
                puts(out, "rm: path too long\n");
                status = 1;
            }
            continue;
        }
        let ap = to_str(&abs[..n]);
        /* Preserve-root failsafe, as in GNU rm. `abs_path` folds "//" and
         * "/." onto "/" and "." into the current directory, so a recursive
         * removal would walk and unlink the whole tree - the root volume, or
         * the caller's own directory - before anybody could stop it. Both the
         * resolved path and the literal argument are checked: the literals are
         * what GNU names in its refusal, and they are the only way to tell
         * `rm -r .` apart from `rm -r $PWD`, which stays legal. */
        if recursive && ap == "/" {
            puts(out, "rm: it is dangerous to operate recursively on '/'\n");
            status = 1;
            continue;
        }
        if recursive && (paths[pi] == b"." || paths[pi] == b"..") {
            puts(out, "rm: refusing to remove '.' or '..' directory: skipping ");
            putb(out, paths[pi]);
            putc(out, b'\n');
            status = 1;
            continue;
        }
        match fs::stat(ap) {
            None => {
                if !force {
                    puts(out, "rm: cannot remove: ");
                    putb(out, paths[pi]);
                    puts(out, ": no such file or directory\n");
                    status = 1;
                }
            }
            Some(st) if st.mode == fs::MODE_DIR && !recursive => {
                if dir_ok {
                    /* `-d` turns rm into rmdir for this operand: the kernel
                     * unlink refuses a non-empty directory, so an empty one
                     * goes and anything else is reported without touching the
                     * contents. -f does not soften that (it only silences
                     * "no such file"), same as coreutils. */
                    if fs::unlink(ap) {
                        if verbose {
                            puts(out, "removed directory '");
                            putb(out, paths[pi]);
                            puts(out, "'\n");
                        }
                    } else {
                        puts(out, "rm: cannot remove '");
                        putb(out, paths[pi]);
                        puts(out, "': Directory not empty\n");
                        status = 1;
                    }
                } else {
                    /* -f suppresses "no such file", not "this is a directory":
                     * `rm -f /temp` used to exit 0 with no output while the
                     * directory was still there, so a clean-up loop believed it
                     * had removed everything it was pointed at. */
                    puts(out, "rm: cannot remove '");
                    putb(out, paths[pi]);
                    puts(out, "': is a directory (use -r)\n");
                    status = 1;
                }
            }
            _ => {
                if recursive {
                    remove_recursive("rm", shell, ap, paths[pi], out, &mut status, verbose);
                } else if fs::unlink(ap) {
                    if verbose {
                        puts(out, "removed '");
                        putb(out, paths[pi]);
                        puts(out, "'\n");
                    }
                } else if !force {
                    puts(out, "rm: cannot remove: ");
                    putb(out, paths[pi]);
                    putc(out, b'\n');
                    status = 1;
                }
            }
        }
    }
    status
}

fn cmd_rmdir(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    /* rmdir never looked at a single argument: `rmdir -p a/b` tried to remove
     * a directory called "-p" and then died on "no such file", `rmdir -- x`
     * did the same with "--", and `rmdir .` on an empty directory really
     * unlinked the shell's own cwd and left the session standing in a
     * directory that no longer existed. The literal "." / ".." refusal is
     * the one GNU rmdir makes, and it is the only thing standing between a
     * typo and a dangling cwd. */
    let mut parents = false;
    let mut ignore_nonempty = false;
    let mut paths: [&[u8]; MAX_ARGS] = [&[]; MAX_ARGS];
    let mut pc = 0;
    let mut opts_done = false;
    for k in 1..cmd.argc {
        let a = cmd.argv[k];
        if !opts_done && a == b"--" {
            opts_done = true;
        } else if !opts_done && a.len() > 1 && a[0] == b'-' {
            if a == b"--parents" {
                parents = true;
                continue;
            }
            if a == b"--ignore-fail-on-non-empty" {
                ignore_nonempty = true;
                continue;
            }
            if a.starts_with(b"--") {
                puts(out, "rmdir: unrecognized option '");
                putb(out, a);
                puts(out, "'\n");
                return 1;
            }
            for &f in &a[1..] {
                match f {
                    b'p' => parents = true,
                    _ => {
                        puts(out, "rmdir: invalid option -- '");
                        putc(out, f);
                        puts(out, "'\n");
                        return 1;
                    }
                }
            }
        } else if pc < MAX_ARGS {
            paths[pc] = a;
            pc += 1;
        }
    }
    if pc == 0 {
        puts(out, "rmdir: missing operand\n");
        return 1;
    }
    let mut status = 0;
    for pi in 0..pc {
        let mut arg = paths[pi];
        loop {
            if arg == b"." || arg == b".." {
                puts(out, "rmdir: refusing to remove '.' or '..' directory: skipping ");
                putb(out, arg);
                putc(out, b'\n');
                status = 1;
                break;
            }
            let mut abs = [0u8; PATH_MAX];
            let n = shell.abs_path(arg, &mut abs);
            if n == 0 {
                puts(out, "rmdir: path too long\n");
                status = 1;
                break;
            }
            let ap = to_str(&abs[..n]);
            let rc = fs::rmdir(ap);
            if rc != 0 {
                if !(ignore_nonempty && rc == sys::SVC_ENOTEMPTY) {
                    puts(out, "rmdir: failed to remove '");
                    putb(out, arg);
                    puts(out, "': ");
                    puts(out, sys::svc_error_name(rc));
                    putc(out, b'\n');
                    status = 1;
                }
                break;
            }
            if !parents {
                break;
            }
            /* -p walks up: drop the last component and try its parent, which
             * stops as soon as one of them is not empty (or missing). */
            let mut cut = arg.len();
            while cut > 0 && arg[cut - 1] == b'/' {
                cut -= 1;
            }
            let mut slash = cut;
            while slash > 0 && arg[slash - 1] != b'/' {
                slash -= 1;
            }
            if slash == 0 {
                break;
            }
            let mut end = slash;
            while end > 0 && arg[end - 1] == b'/' {
                end -= 1;
            }
            if end == 0 {
                break;
            }
            arg = &arg[..end];
        }
    }
    status
}

/// True when `child` is `parent` itself or lies underneath it. Both paths are
/// canonical absolute paths (path::normalize has folded "." and ".." and drops
/// trailing slashes), so a prefix test on whole segments is exact: "/a/bc"
/// must not count as being inside "/a/b".
fn path_within(child: &str, parent: &str) -> bool {
    let p = parent.trim_end_matches('/');
    if p.is_empty() {
        /* The root: every absolute path is inside it. */
        return true;
    }
    if child == p {
        return true;
    }
    let cb = child.as_bytes();
    let pb = p.as_bytes();
    cb.len() > pb.len() && cb.starts_with(pb) && cb[pb.len()] == b'/'
}

/* `prog` is the command that owns the message: `cp` copies, and `mv` reuses
 * the same walk when a move has to be emulated (cross-mount, or a back end
 * without rename), so a failure there must not be reported as `cp:`. */
fn copy_file(prog: &str, _shell: &Shell, src: &str, dst: &str, out: &mut dyn Sink, status: &mut i32) {
    if src == dst {
        puts(out, prog);
        puts(out, ": '");
        putb(out, src.as_bytes());
        puts(out, "' and '");
        putb(out, dst.as_bytes());
        puts(out, "' are the same file\n");
        *status = 1;
        return;
    }
    let fd = match fs::open(src, false) {
        Some(f) => f,
        None => {
            puts(out, prog);
            puts(out, ": cannot open for read: ");
            putb(out, src.as_bytes());
            putc(out, b'\n');
            *status = 1;
            return;
        }
    };
    /* Stream the file through a fixed buffer. This used to read once into a
     * single 4 KiB buffer and write that: `cp` copied the first block of any
     * larger file and reported success, which is silent data loss on a
     * command people trust to make a backup. Both descriptors are closed on
     * every path - the shell lives for the whole session and the kernel's
     * table holds 16 of them. */
    /* Refuse to overwrite if the destination cannot be removed. Otherwise
     * an open inode may be partially overwritten and then fail cleanup. */
    if fs::stat(dst).is_some() && !fs::unlink(dst) {
        fs::close(fd);
        puts(out, prog);
        puts(out, ": cannot replace destination: ");
        putb(out, dst.as_bytes());
        putc(out, 10);
        *status = 1;
        return;
    }
    let d_fd = match fs::openat(fs::AT_FDCWD, dst, fs::O_WRONLY | fs::O_CREAT | fs::O_EXCL) {
        Ok(f) => f,
        Err(_) => {
            fs::close(fd);
            puts(out, prog);
            puts(out, ": cannot create: ");
            putb(out, dst.as_bytes());
            putc(out, b'\n');
            *status = 1;
            return;
        }
    };
    let mut buf = [0u8; fs::IO_MAX];
    let mut error = 0;

    loop {
        let n = fs::read(fd, &mut buf);
        if n < 0 {
            error = n;
            break;
        }
        if n == 0 {
            break;
        }
        if let Err(code) = fs::write_all_result(d_fd, &buf[..n as usize]) {
            error = code;
            break;
        }
    }
    fs::close(fd);
    fs::close(d_fd);
    if error < 0 {
        *status = 1;
        puts(out, prog);
        puts(out, if error == crate::sys::SVC_ENOSPC { ": no space left on device: " }
                  else if error == crate::sys::SVC_EFBIG { ": file too large: " }
                  else { ": copy failed: " });
        putb(out, dst.as_bytes());
        putc(out, b'\n');
        let _ = fs::unlink(dst);
    }
}

fn copy_recursive(prog: &str, shell: &Shell, src_ap: &str, src_path: &[u8], dst_ap: &str, dst_path: &[u8], out: &mut dyn Sink, status: &mut i32) {
    match fs::stat(src_ap) {
        None => {
            dir_error(out, prog, src_path, "cannot stat source");
            *status = 1;
        }
        Some(st) if st.mode == fs::MODE_DIR => {
            if !fs::stat(dst_ap).is_none() {
                // ok, already exists
            } else if !fs::mkdir(dst_ap) {
                puts(out, prog);
                puts(out, ": cannot create directory: ");
                putb(out, dst_path);
                putc(out, b'\n');
                *status = 1;
                return;
            }
            let mut index = 0usize;
            loop {
                let e = match dir_entry_at(src_ap, index) {
                    DirPick::Entry(e) => e,
                    DirPick::End => break,
                    DirPick::Unopenable => {
                        dir_error(out, prog, src_path, "cannot open directory");
                        *status = 1;
                        return;
                    }
                    DirPick::Unreadable => {
                        dir_error(out, prog, src_path, "cannot read directory");
                        *status = 1;
                        return;
                    }
                };
                if is_dot_entry(e.name()) {
                    index += 1;
                    continue;
                }
                {
                    let nm = e.name();
                    let mut csrc = [0u8; PATH_MAX];
                    let cl = join_path(src_path, nm.as_bytes(), &mut csrc);
                    let mut csrc_abs = [0u8; PATH_MAX];
                    let cn = shell.abs_path(&csrc[..cl], &mut csrc_abs);
                    let cap = to_str(&csrc_abs[..cn]);
                    let mut cdst = [0u8; PATH_MAX];
                    let dl = join_path(dst_path, nm.as_bytes(), &mut cdst);
                    let mut cdst_abs = [0u8; PATH_MAX];
                    let dn = shell.abs_path(&cdst[..dl], &mut cdst_abs);
                    let dap = to_str(&cdst_abs[..dn]);
                    copy_recursive(prog, shell, cap, &csrc[..cl], dap, &cdst[..dl], out, status);
                }
                index += 1;
            }
        }
        Some(_) => copy_file(prog, shell, src_ap, dst_ap, out, status),
    }
}

fn cmd_cp(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut recursive = false;
    let mut args: [&[u8]; MAX_ARGS] = [&[]; MAX_ARGS];
    let mut ac = 0;
    let mut opts_done = false;
    for k in 1..cmd.argc {
        let a = cmd.argv[k];
        if !opts_done && a == b"--" {
            opts_done = true;
        } else if !opts_done && a.len() > 1 && a[0] == b'-' {
            if a == b"--recursive" {
                recursive = true;
                continue;
            }
            if a.starts_with(b"--") {
                puts(out, "cp: unrecognized option '");
                putb(out, a);
                puts(out, "'\n");
                return 1;
            }
            for &f in &a[1..] {
                match f {
                    /* Only the bundled forms were understood before, and an
                     * unrecognised one became a source operand: `cp -rf a b`
                     * asked to copy a file called "-rf" and then refused with
                     * "target 'b' is not a directory", so the backup it was
                     * supposed to make silently never happened. */
                    b'r' | b'R' => recursive = true,
                    b'f' => {} /* cp already replaces the target; accepted */
                    _ => {
                        puts(out, "cp: invalid option -- '");
                        putc(out, f);
                        puts(out, "'\n");
                        return 1;
                    }
                }
            }
        } else if ac < MAX_ARGS {
            args[ac] = a;
            ac += 1;
        }
    }
    if ac < 2 {
        /* One operand names a source that has nowhere to go; GNU says so and
         * repeats it, so the message tells the reader which file was left
         * out instead of a bare "missing operand". */
        if ac == 0 {
            puts(out, "cp: missing file operand\n");
        } else {
            puts(out, "cp: missing destination file operand after '");
            putb(out, args[0]);
            puts(out, "'\n");
        }
        return 1;
    }
    let dest = args[ac - 1];
    let mut dabs = [0u8; PATH_MAX];
    let dn = shell.abs_path(dest, &mut dabs);
    let dest_is_dir = fs::stat(to_str(&dabs[..dn]))
        .map(|s| s.mode == fs::MODE_DIR)
        .unwrap_or(false);
    /* With several sources the destination has to be a directory. Against a
     * plain file every copy would land on the same name, so the last source
     * wins and the earlier ones are silently lost - the VFS create replaces
     * the directory entry, it does not refuse an existing target. */
    if ac > 2 && !dest_is_dir {
        puts(out, "cp: target '");
        putb(out, dest);
        puts(out, "' is not a directory\n");
        return 1;
    }
    let mut status = 0;
    for k in 0..ac - 1 {
        let mut sabs = [0u8; PATH_MAX];
        let sn = shell.abs_path(args[k], &mut sabs);
        let sap = to_str(&sabs[..sn]);
        let mut cdst = [0u8; PATH_MAX];
        let mut cdst_abs = [0u8; PATH_MAX];
        let dap_str;
        let dpath;
        // If the destination is an existing directory, copy into it.
        if dest_is_dir {
            let nm = match fs::stat(sap) {
                Some(_) => {
                    // derive name from source
                    let mut i = args[k].len();
                    while i > 0 && args[k][i - 1] != b'/' {
                        i -= 1;
                    }
                    &args[k][i..]
                }
                None => &[][..],
            };
            let cdn = join_path(dest, nm, &mut cdst);
            let cn = shell.abs_path(&cdst[..cdn], &mut cdst_abs);
            dap_str = to_str(&cdst_abs[..cn]);
            dpath = &cdst[..cdn];
        } else {
            dap_str = to_str(&dabs[..dn]);
            dpath = dest;
        }
        if recursive {
            /* "cp -r /s /s/2" walks the source while writing the copy into a
             * directory the walk itself is filling: the listing grows under
             * the cursor and the copy descends /s/2/2/2/... until the path
             * overflows, spraying a 250-character "cannot create directory"
             * and leaving that garbage tree on the volume. GNU cp refuses the
             * shape up front, and so do we: the destination is the source or
             * lives inside it, so no copy can ever be complete. */
            let src_is_dir = fs::stat(sap).map(|s| s.mode == fs::MODE_DIR).unwrap_or(false);
            if src_is_dir && path_within(dap_str, sap) {
                puts(out, "cp: cannot copy a directory, '");
                putb(out, args[k]);
                puts(out, "', into itself, '");
                putb(out, dpath);
                puts(out, "'\n");
                status = 1;
                continue;
            }
            copy_recursive("cp", shell, sap, args[k], dap_str, dpath, out, &mut status);
        } else {
            /* `cp dir file` used to run the directory through copy_file: the
             * open succeeds, every read fails, an empty destination is
             * created, then deleted again and the user is told "write failed".
             * Say what is actually wrong instead, the way GNU cp does. */
            let src_is_dir = fs::stat(sap).map(|s| s.mode == fs::MODE_DIR).unwrap_or(false);
            if src_is_dir {
                puts(out, "cp: -r not specified; omitting directory '");
                putb(out, args[k]);
                puts(out, "'\n");
                status = 1;
                continue;
            }
            copy_file("cp", shell, sap, dap_str, out, &mut status);
        }
    }
    status
}

/* A move the rename syscall cannot perform: the two paths live on different
 * mounts (the kernel answers EXDEV), or the owning back end has no rename
 * operation at all (ENOTSUP). Both are real moves
 * the user asked for, so do what mv(1) does: copy the contents, then drop the
 * source - and drop the source only once the copy is complete, so a failure
 * half way leaves the original where it was. */
fn move_by_copy(shell: &Shell, src_ap: &str, src_disp: &[u8], dst_ap: &str, out: &mut dyn Sink) -> bool {
    let is_dir = fs::stat(src_ap).map(|s| s.mode == fs::MODE_DIR).unwrap_or(false);
    if is_dir && path_within(dst_ap, src_ap) {
        puts(out, "mv: cannot move '");
        putb(out, src_disp);
        puts(out, "' into a subdirectory of itself, '");
        putb(out, dst_ap.as_bytes());
        puts(out, "'\n");
        return false;
    }
    let mut bad = 0i32;
    if is_dir {
        copy_recursive("mv", shell, src_ap, src_disp, dst_ap, dst_ap.as_bytes(), out, &mut bad);
    } else {
        copy_file("mv", shell, src_ap, dst_ap, out, &mut bad);
    }
    if bad != 0 {
        return false;
    }
    if is_dir {
        remove_recursive("mv", shell, src_ap, src_disp, out, &mut bad, false);
        return bad == 0;
    }
    if !fs::unlink(src_ap) {
        puts(out, "mv: cannot remove source: ");
        putb(out, src_disp);
        putc(out, b'\n');
        return false;
    }
    true
}

fn cmd_ln(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    if cmd.argc != 3 || cmd.argv[1].starts_with(b"-") {
        puts(out, "usage: ln <file> <new-name> (NovusFS hard link)\n");
        return 2;
    }
    let mut from = [0u8; PATH_MAX];
    let mut to = [0u8; PATH_MAX];
    let f = shell.abs_path(cmd.argv[1], &mut from);
    let t = shell.abs_path(cmd.argv[2], &mut to);
    let rc = if f != 0 && t != 0 {
        fs::link(to_str(&from[..f]), to_str(&to[..t]))
    } else {
        sys::SVC_EINVAL
    };
    if rc == 0 { return 0; }
    puts(out, "ln: ");
    puts(out, sys::svc_error_name(rc));
    putc(out, b'\n');
    1
}

fn cmd_mv(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    /* Options were never parsed here: every argument was an operand, so
     * `mv -f a b` counted "-f" as the source and the last name as the
     * destination of a two-source move, then failed with "target 'b' is not
     * a directory" - a move that should have been trivial. */
    let mut args: [&[u8]; MAX_ARGS] = [&[]; MAX_ARGS];
    let mut ac = 0;
    let mut opts_done = false;
    for k in 1..cmd.argc {
        let a = cmd.argv[k];
        if !opts_done && a == b"--" {
            opts_done = true;
        } else if !opts_done && a.len() > 1 && a[0] == b'-' {
            if a == b"--force" {
                continue;
            }
            if a.starts_with(b"--") {
                puts(out, "mv: unrecognized option '");
                putb(out, a);
                puts(out, "'\n");
                return 1;
            }
            for &f in &a[1..] {
                match f {
                    b'f' => {} /* rename already replaces the target */
                    _ => {
                        /* -i and -n cannot be honoured: there is no prompt
                         * and rename always overwrites, so accepting them
                         * would quietly do the opposite of what was asked. */
                        puts(out, "mv: invalid option -- '");
                        putc(out, f);
                        puts(out, "'\n");
                        return 1;
                    }
                }
            }
        } else if ac < MAX_ARGS {
            args[ac] = a;
            ac += 1;
        }
    }
    if ac < 2 {
        /* Zero operands never reached a rename and returned 1 with a message
         * that did not say which operand was missing; a single operand has a
         * source but no target, which GNU spells out. */
        if ac == 0 {
            puts(out, "mv: missing file operand\n");
        } else {
            puts(out, "mv: missing destination file operand after '");
            putb(out, args[0]);
            puts(out, "'\n");
        }
        return 1;
    }
    let dest = args[ac - 1];
    let mut dabs = [0u8; PATH_MAX];
    let dn = shell.abs_path(dest, &mut dabs);
    let dap = to_str(&dabs[..dn]);
    let dest_is_dir = fs::stat(dap).map(|s| s.mode == fs::MODE_DIR).unwrap_or(false);
    /* Several sources need a directory target. Against a plain file this loop
     * renames every source onto the same name: the first one is replaced by
     * the second (rename overwrites), so the command "succeeds" while quietly
     * destroying the first file. */
    if ac > 2 && !dest_is_dir {
        puts(out, "mv: target '");
        putb(out, dest);
        puts(out, "' is not a directory\n");
        return 1;
    }
    let mut status = 0;
    for k in 0..ac - 1 {
        let src = args[k];
        let mut sabs = [0u8; PATH_MAX];
        let sn = shell.abs_path(src, &mut sabs);
        let sap = to_str(&sabs[..sn]);
        // Resolve the target path (into an existing directory, or the literal
        // destination) into a stack buffer so we need no allocation.
        let mut tbuf = [0u8; PATH_MAX];
        let tn = if dest_is_dir {
            let mut i = src.len();
            while i > 0 && src[i - 1] != b'/' {
                i -= 1;
            }
            join_path(dest, &src[i..], &mut tbuf)
        } else {
            shell.abs_path(dest, &mut tbuf)
        };
        let target = to_str(&tbuf[..tn]);
        let rc = fs::rename_code(sap, target);
        if rc == 0 {
            continue;
        }
        /* Both of these mean "the rename syscall cannot do it, the move can
         * still happen": different mounts, or a back end without rename. */
        if rc == sys::SVC_EXDEV || rc == sys::SVC_ENOTSUP {
            if !move_by_copy(shell, sap, src, target, out) {
                status = 1;
            }
            continue;
        }
        puts(out, "mv: cannot move '");
        putb(out, src);
        puts(out, "'\n");
        status = 1;
    }
    status
}

/* WOW32: run a PE32 image straight from a VFS path. Unlike a bare app name
 * this does not go through the built-in table, so any installed .exe works. */
fn cmd_run(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    if cmd.argc < 2 {
        puts(out, "run: missing PE32 path\n");
        return 1;
    }
    let mut abs = [0u8; PATH_MAX];
    let n = shell.abs_path(cmd.argv[1], &mut abs);
    let path = to_str(&abs[..n]);
    if fs::pe32_exec(path) {
        0
    } else {
        puts(out, "run: cannot start '");
        putb(out, cmd.argv[1]);
        puts(out, "'\n");
        1
    }
}

/* Install a Windows executable into /Program Files/WinApps. The live ISO root
 * is read-only, so a real install needs a persistent root (an installed
 * system or a mounted writable volume); the copy failure is reported rather
 * than claiming an install that will vanish at reboot. */
fn cmd_install(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    if cmd.argc < 2 {
        puts(out, "install: missing source .exe\n");
        return 1;
    }
    let src_arg = cmd.argv[1];
    let mut src_abs = [0u8; PATH_MAX];
    let sn = shell.abs_path(src_arg, &mut src_abs);
    let src_path = to_str(&src_abs[..sn]);
    let mut i = src_arg.len();
    while i > 0 && src_arg[i - 1] != b'/' { i -= 1; }
    let leaf = &src_arg[i..];
    if leaf.is_empty() {
        puts(out, "install: bad source name\n");
        return 1;
    }
    let _ = fs::mkdir("/Program Files/WinApps");
    let mut dest = [0u8; PATH_MAX];
    let dn = join_path(b"/Program Files/WinApps", leaf, &mut dest);
    let dpath = to_str(&dest[..dn]);
    let input = match fs::open(src_path, false) {
        Some(fd) => fd,
        None => {
            puts(out, "install: cannot read '");
            putb(out, src_arg);
            puts(out, "'\n");
            return 1;
        }
    };
    let output = match fs::openat(fs::AT_FDCWD, dpath, fs::O_WRONLY | fs::O_CREAT) {
        Ok(fd) => fd,
        Err(_) => {
            fs::close(input);
            puts(out, "install: destination is read-only\n");
            return 1;
        }
    };
    let mut buf = [0u8; 4096];
    let mut total = 0u64;
    loop {
        let n = fs::read(input, &mut buf);
        if n <= 0 { break; }
        let n = n as usize;
        if fs::write(output, &buf[..n]) <= 0 { break; }
        total += n as u64;
    }
    fs::close(input);
    fs::close(output);
    puts(out, "installed ");
    putb(out, leaf);
    puts(out, " (");
    put_dec(out, total);
    puts(out, " bytes) -> ");
    puts(out, dpath);
    putc(out, b'\n');
    0
}

fn cmd_stat(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    if cmd.argc < 2 {
        puts(out, "stat: missing operand\n");
        return 1;
    }
    let mut status = 0;
    for k in 1..cmd.argc {
        let a = cmd.argv[k];
        let mut abs = [0u8; PATH_MAX];
        let n = shell.abs_path(a, &mut abs);
        let ap = to_str(&abs[..n]);
        match fs::stat(ap) {
            Some(st) => {
                puts(out, "  File: ");
                putb(out, a);
                putc(out, b'\n');
                puts(out, "  Size: ");
                put_dec(out, st.size as u64);
                putc(out, b'\n');
                puts(out, "  Type: ");
                puts(out, if st.mode == fs::MODE_DIR { "directory" } else { "regular file" });
                putc(out, b'\n');
            }
            None => {
                puts(out, "stat: cannot stat '");
                putb(out, a);
                puts(out, "'\n");
                status = 1;
            }
        }
    }
    status
}

fn cmd_env(shell: &mut Shell, _cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    for v in shell.vars.iter() {
        putb(out, &v.name[..v.nlen]);
        putc(out, b'=');
        putb(out, &v.val[..v.vlen]);
        putc(out, b'\n');
    }
    0
}

fn cmd_export(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    if cmd.argc <= 1 {
        return cmd_env(shell, cmd, _stdin, out);
    }
    for k in 1..cmd.argc {
        let a = cmd.argv[k];
        let mut eq = None;
        for (i, &b) in a.iter().enumerate() {
            if b == b'=' {
                eq = Some(i);
                break;
            }
        }
        match eq {
            Some(p) => {
                shell.set_var(&a[..p], &a[p + 1..]);
            }
            None => {
                // Export an existing variable (no value change). Copy the value
                // out first so the immutable borrow ends before the mutable one.
                if let Some(val) = shell.get_var(a) {
                    let mut v = [0u8; 64];
                    let mut vl = 0;
                    for &b in val {
                        if vl < 64 {
                            v[vl] = b;
                            vl += 1;
                        }
                    }
                    shell.set_var(a, &v[..vl]);
                }
            }
        }
    }
    0
}

fn cmd_unset(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    for k in 1..cmd.argc {
        shell.del_var(cmd.argv[k]);
    }
    let _ = out;
    0
}

fn cmd_clear(_shell: &mut Shell, _cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    out.clear_screen();
    0
}

fn cmd_ps(_shell: &mut Shell, _cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    use core::fmt::{self, Write};

    struct Output<'a>(&'a mut dyn Sink);
    impl Write for Output<'_> {
        fn write_str(&mut self, s: &str) -> fmt::Result {
            self.0.write(s.as_bytes());
            Ok(())
        }
    }

    let mut records = [sys::ProcessInfo::default(); sys::PROCESS_MAX];
    let count = sys::process_list(&mut records);
    if count < 0 {
        puts(out, "ps: cannot query tasks\n");
        return 1;
    }
    let mut out = Output(out);
    let _ = writeln!(out, "{:>20} {:>20} {:<9} NAME", "PID", "PPID", "STATE");
    for record in &records[..count as usize] {
        let name_len = record.name.iter().position(|&b| b == 0).unwrap_or(record.name.len());
        let state = match record.state {
            1 => "READY",
            2 => "RUNNING",
            3 => "EXITED",
            4 => "BLOCKED",
            5 => "SUSPENDED",
            _ => "?",
        };
        let _ = writeln!(out, "{:>20} {:>20} {:<9} {}", record.pid, record.ppid,
                         state, to_str(&record.name[..name_len]));
    }
    0
}

/// "UTC+08:00" / "UTC-03:00", from the rules in apps/src/tzfmt.rs so the host
/// test drives the same code. The old two-entry label answered "UTC" for every
/// offset but +8: `date` under a +5 kernel zone printed a shifted time beside a
/// "UTC" that denied the shift, and a west-of-UTC zone could not be named.
fn put_tz(out: &mut dyn Sink, hours: i64) {
    let mut buf = [0u8; 9];

    if let Some(n) = crate::tzfmt::format_hours(hours, &mut buf) {
        out.write(&buf[..n]);
    }
}

/// The zone beside a clock reading, or an honest "unknown" when the kernel
/// refused the read. `sys::tz_hours` answers `None` for a refusal instead of
/// letting the errno (-6 = SVC_EPERM) be formatted as a zone, which is how a
/// +8 machine could print "UTC-06:00".
fn put_clock_zone(out: &mut dyn Sink) {
    match crate::sys::tz_hours() {
        Some(hours) => put_tz(out, hours),
        None => puts(out, "zone unavailable"),
    }
}

fn cmd_tz(_shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    if cmd.argc == 3 && cmd.argv[1] == b"set" {
        let Some(hours) = crate::tzfmt::parse_hours(cmd.argv[2]) else {
            puts(out, "tz: expected a whole-hour offset from -14 to +14, for example UTC+8 or -3\n");
            return 1;
        };
        if !crate::sys::tz_set(hours) {
            puts(out, "tz: the kernel rejected that offset\n");
            return 1;
        }
    } else if cmd.argc != 1 && !(cmd.argc == 2 && cmd.argv[1] == b"show") {
        puts(out, "usage: tz [show | set <UTC+N | UTC-N | N | -N>]\n");
        return 1;
    }
    put_clock_zone(out);
    putc(out, b'\n');
    0
}

fn cmd_date(_shell: &mut Shell, _cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let Some(now) = crate::sys::localtime() else {
        puts(out, "date: RTC unavailable\n");
        return 1;
    };
    put_dec(out, now.year as u64);
    for (separator, value) in [
        (b'-', now.month), (b'-', now.day), (b' ', now.hour),
        (b':', now.minute), (b':', now.second),
    ] {
        putc(out, separator);
        if value < 10 {
            putc(out, b'0');
        }
        put_dec(out, value as u64);
    }
    putc(out, b' ');
    put_clock_zone(out);
    putc(out, b'\n');
    0
}

fn cmd_forktest(_shell: &mut Shell, _cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let child = crate::sys::fork();
    if child == 0 {
        crate::sys::write(b"forktest: child exiting with 7\n");
        crate::sys::exit(7);
    }
    if child < 0 {
        puts(out, "forktest: fork failed\n");
        return 1;
    }
    match crate::sys::wait(child as u64) {
        Ok(code) => {
            puts(out, "forktest: wait returned ");
            if code < 0 {
                putc(out, b'-');
            }
            put_dec(out, code.unsigned_abs() as u64);
            putc(out, b'\n');
            if code == 7 { 0 } else { 1 }
        }
        Err(_) => {
            puts(out, "forktest: wait failed\n");
            1
        }
    }
}

fn cmd_memtest(_shell: &mut Shell, _cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    const LEN: usize = 1024 * 1024;
    let addr = crate::sys::mmap(LEN, crate::sys::PROT_READ | crate::sys::PROT_WRITE);
    let ok = if addr > 0 {
        let ptr = addr as *mut u8;
        let mut valid = true;
        for i in 0..LEN {
            unsafe { ptr.add(i).write_volatile((i ^ (i >> 12)) as u8) };
        }
        for i in 0..LEN {
            valid &= unsafe { ptr.add(i).read_volatile() } == (i ^ (i >> 12)) as u8;
        }
        crate::sys::munmap(addr as u64, LEN) == 0 && valid
    } else {
        false
    };
    puts(out, if ok { "memtest: PASS
" } else { "memtest: FAIL
" });
    if ok { 0 } else { 1 }
}

fn cmd_seektest(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    if cmd.argc != 2 {
        puts(out, "usage: seektest <nonempty file>\n");
        return 2;
    }
    let mut path = [0u8; PATH_MAX];
    let n = shell.abs_path(cmd.argv[1], &mut path);
    let path = to_str(&path[..n]);
    let Some(stat) = fs::stat(path).filter(|s| s.mode == fs::MODE_FILE && s.size > 0) else {
        puts(out, "seektest: expected a nonempty file\n");
        return 1;
    };
    let Some(fd) = fs::open(path, false) else {
        puts(out, "seektest: cannot open file\n");
        return 1;
    };
    let mut first = [0u8; 1];
    let mut again = [0u8; 1];
    let ok = fs::read(fd, &mut first) == 1
        && fs::lseek(fd, -1, fs::SEEK_CUR) == 0
        && fs::read(fd, &mut again) == 1
        && first == again
        && fs::lseek(fd, 0, fs::SEEK_END) == stat.size as i64
        && fs::read(fd, &mut again) == 0
        && fs::lseek(fd, 1, fs::SEEK_END) == stat.size as i64 + 1
        && fs::read(fd, &mut again) == 0
        && fs::lseek(fd, -1, fs::SEEK_SET) == sys::SVC_EINVAL
        && fs::lseek(fd, 0, fs::SEEK_CUR) == stat.size as i64 + 1
        && fs::lseek(fd, 0, fs::SEEK_SET) == 0;
    fs::close(fd);
    puts(out, if ok { "seektest: PASS\n" } else { "seektest: FAIL\n" });
    if ok { 0 } else { 1 }
}

/// Run the native filesystem ABI checks in Ring 3, using a private directory
/// on the writable test root. An existing directory is never reused.
pub fn run_iotest() -> bool {
    use core::fmt::Write;

    const DIR: &str = "/.iotest";
    const FILE: &str = "/.iotest/file";
    const LINK: &str = "/.iotest/link";
    const OTHER: &str = "/.iotest/other";

    struct Serial;
    impl Write for Serial {
        fn write_str(&mut self, s: &str) -> core::fmt::Result {
            sys::console_write(s.as_bytes());
            Ok(())
        }
    }
    struct Fd(u64);
    impl Drop for Fd {
        fn drop(&mut self) { fs::close(self.0); }
    }

    let test = || -> Result<(), (&'static str, i64, i64)> {
        macro_rules! eq {
            ($name:literal, $actual:expr, $expected:expr) => {{
                let actual = $actual;
                let expected = $expected;
                if actual != expected { return Err(($name, actual, expected)); }
            }};
        }
        macro_rules! check {
            ($name:literal, $condition:expr) => {
                eq!($name, i64::from($condition), 1)
            };
        }
        let open = |dir, path, flags| fs::openat(dir, path, flags).map(Fd);
        let open_rc = |dir, path, flags| open(dir, path, flags).err().unwrap_or(0);
        let root = fs::AT_FDCWD;
        let ro = fs::O_RDONLY;
        let wo = fs::O_WRONLY;
        let rw = fs::O_RDWR;
        let create = fs::O_CREAT | fs::O_EXCL;
        eq!("openat missing", open_rc(root, FILE, ro), sys::SVC_ENOENT);
        eq!("open legacy missing", sys::call(8, b"/.iotest/file\0".as_ptr() as u64, 0, 0, 0), sys::SVC_ENOENT);
        eq!("absent after open", open_rc(root, FILE, ro), sys::SVC_ENOENT);
        eq!("openat bad flags", open_rc(root, FILE, 1 << 31), sys::SVC_EINVAL);
        eq!("openat bad path length", sys::call(55, root as u64, b"/\0".as_ptr() as u64, ro as u64, 1), sys::SVC_EINVAL);

        let dir = fs::opendir(DIR).map(Fd).ok_or(("opendir", 0, 1))?;
        let dir_stat = fs::fstat(dir.0).map_err(|rc| ("fstat directory", rc, 0))?;
        check!("directory type", dir_stat.mode == fs::MODE_DIR);
        let fd = open(dir.0 as i64, "file", rw | create)
            .map_err(|rc| ("openat relative create", rc, 0))?;
        eq!("openat exclusive", open_rc(root, FILE, rw | create | fs::O_TRUNC), sys::SVC_EEXIST);
        eq!("openat invalid dirfd", open_rc(i64::MAX, "file", ro), sys::SVC_EBADF);
        eq!("openat nondir fd", open_rc(fd.0 as i64, "file", ro), sys::SVC_ENOTDIR);
        check!("absolute ignores dirfd", open(i64::MAX, FILE, ro).is_ok());

        let mut small = [0xFF; 8];
        eq!("writev", fs::writev(fd.0, &[b"ab", b"", b"cde"]), 5);
        eq!("pread short", fs::pread(fd.0, &mut small, 1), 4);
        check!("pread data and short tail", &small[..5] == b"bcde\xff");
        eq!("pwrite", fs::pwrite(fd.0, b"Z", 2), 1);
        eq!("positioned IO preserves cursor", fs::lseek(fd.0, 0, fs::SEEK_CUR), 5);
        eq!("read EOF", fs::read(fd.0, &mut small), 0);
        eq!("seek SET", fs::lseek(fd.0, 0, fs::SEEK_SET), 0);
        eq!("read zero", fs::read(fd.0, &mut []), 0);
        eq!("read invalid buffer", sys::call(9, fd.0, 0, 1, 0), sys::SVC_EFAULT);
        let (head, tail) = small.split_at_mut(2);
        tail.fill(0xFF);
        eq!("readv short", fs::readv(fd.0, &mut [head, tail]), 5);
        check!("readv scatter", &small == b"abZde\xff\xff\xff");
        eq!("seek CUR", fs::lseek(fd.0, -2, fs::SEEK_CUR), 3);
        eq!("seek END beyond EOF", fs::lseek(fd.0, 3, fs::SEEK_END), 8);
        eq!("read beyond EOF", fs::read(fd.0, &mut small), 0);
        eq!("seek negative", fs::lseek(fd.0, -1, fs::SEEK_SET), sys::SVC_EINVAL);
        eq!("failed seek preserves cursor", fs::lseek(fd.0, 0, fs::SEEK_CUR), 8);
        let stat = fs::fstat(fd.0).map_err(|rc| ("fstat file", rc, 0))?;
        check!("fstat size and type", stat.size == 5 && stat.mode == fs::MODE_FILE);
        eq!("unknown ioctl", fs::ioctl(fd.0, 0xFFFF, 0), sys::SVC_ENOTTY);
        eq!("directory seek", fs::lseek(dir.0, 0, fs::SEEK_SET), sys::SVC_ESPIPE);
        eq!("pwrite overflows file limit", fs::pwrite(fd.0, b"X", i64::MAX), sys::SVC_EFBIG);
        eq!("fsync", fs::fsync(fd.0, false), 0);
        eq!("fdatasync", fs::fsync(fd.0, true), 0);

        let read_fd = open(root, FILE, ro).map_err(|rc| ("openat readonly", rc, 0))?;
        eq!("write readonly fd", fs::write(read_fd.0, b"X"), sys::SVC_EBADF);
        let write_fd = open(root, FILE, wo | fs::O_APPEND)
            .map_err(|rc| ("openat append", rc, 0))?;
        eq!("read writeonly fd", fs::read(write_fd.0, &mut small), sys::SVC_EBADF);
        eq!("seek append fd", fs::lseek(write_fd.0, 0, fs::SEEK_SET), 0);
        eq!("pwrite ignores append", fs::pwrite(write_fd.0, b"A", 0), 1);
        eq!("pwrite append cursor unchanged", fs::lseek(write_fd.0, 0, fs::SEEK_CUR), 0);
        eq!("write appends after seek", fs::write(write_fd.0, b"!"), 1);
        eq!("append cursor", fs::lseek(write_fd.0, 0, fs::SEEK_CUR), 6);
        eq!("append actual bytes", fs::read(read_fd.0, &mut small), 6);
        check!("append content", &small[..6] == b"AbZde!");

        eq!("ftruncate shrink", fs::ftruncate(fd.0, 3), 0);
        eq!("truncate extend", fs::truncate(FILE, 8), 0);
        eq!("truncate preserves cursor", fs::lseek(fd.0, 0, fs::SEEK_CUR), 8);
        eq!("read after truncate", fs::pread(fd.0, &mut small, 0), 8);
        check!("truncate zero extension", &small == b"AbZ\0\0\0\0\0");

        let dup = |fd| match fs::dup(fd) {
            rc if rc < 0 => Err(("dup", rc, 0)),
            fd => Ok(Fd(fd as u64)),
        };
        let copy = dup(fd.0)?;
        eq!("dup shares cursor", fs::lseek(copy.0, -1, fs::SEEK_CUR), 7);
        eq!("seek on duplicate updates original", fs::lseek(fd.0, 0, fs::SEEK_CUR), 7);
        eq!("F_GETFL access", fs::fcntl(fd.0, fs::F_GETFL, 0), rw as i64);
        let status = fs::O_APPEND | fs::O_NONBLOCK;
        eq!("F_SETFL sets shared flags", fs::fcntl(copy.0, fs::F_SETFL, status as u64), 0);
        eq!("F_GETFL shared flags", fs::fcntl(fd.0, fs::F_GETFL, 0), (rw | status) as i64);
        eq!("nonblock regular file still reads EOF", fs::lseek(copy.0, 0, fs::SEEK_END), 8);
        eq!("nonblock regular EOF", fs::read(copy.0, &mut small), 0);
        eq!("F_SETFL clears status", fs::fcntl(fd.0, fs::F_SETFL, 0), 0);
        eq!("clear flags shared", fs::fcntl(copy.0, fs::F_GETFL, 0), rw as i64);
        let min = copy.0;
        let next = fs::fcntl(copy.0, fs::F_DUPFD, min);
        if next < 0 { return Err(("F_DUPFD", next, min as i64 + 1)); }
        let next_fd = Fd(next as u64);
        eq!("F_DUPFD skips occupied minimum", next, min as i64 + 1);
        eq!("dup2 replaces target", fs::dup2(read_fd.0, next_fd.0), next);
        eq!("dup2 self is a no-op", fs::dup2(next_fd.0, next_fd.0), next);
        eq!("dup2 replaced access", fs::fcntl(next_fd.0, fs::F_GETFL, 0), ro as i64);
        drop(read_fd);
        eq!("dup2 survives closing source", fs::lseek(next_fd.0, 0, fs::SEEK_CUR), 6);
        drop(next_fd);
        drop(copy);

        // Move the real directory cursor through two descriptors, then mutate
        // the entries at its current position and finish the same traversal.
        let dir_copy = dup(dir.0)?;
        check!("readdir dot", fs::readdir(dir.0).flatten().is_some_and(|e| e.name() == "."));
        check!("readdir shares cursor", fs::readdir(dir_copy.0).flatten().is_some_and(|e| e.name() == ".."));
        let scratch = open(root, LINK, rw | create).map_err(|rc| ("add directory entry", rc, 0))?;
        drop(scratch);
        check!("delete directory entry during scan", fs::unlink(LINK));
        let scratch = open(root, OTHER, rw | create).map_err(|rc| ("replace directory entry", rc, 0))?;
        drop(scratch);
        let mut seen = 0u8;
        for _ in 0..2 {
            let entry = fs::readdir(dir_copy.0).flatten().ok_or(("read mutated directory", 0, 1))?;
            seen |= match entry.name() { "file" => 1, "other" => 2, _ => 0 };
        }
        eq!("complete mutated directory", seen as i64, 3);
        check!("readdir EOF", matches!(fs::readdir(dir.0), Some(None)));
        check!("cleanup tested directory entry", fs::unlink(OTHER));
        drop(dir_copy);
        drop(dir);
        eq!("rmdir nonempty", fs::rmdir(DIR), sys::SVC_ENOTEMPTY);

        let mut holders: [Option<Fd>; 16] = core::array::from_fn(|_| None);
        for holder in &mut holders {
            match open(root, FILE, ro) {
                Ok(held) => *holder = Some(held),
                Err(sys::SVC_EMFILE) => break,
                Err(rc) => return Err(("fill fd table", rc, sys::SVC_EMFILE)),
            }
        }
        eq!("fd table reaches all 16 slots", holders.iter().flatten().count() as i64 + 2, 16);
        eq!("EMFILE cannot create", open_rc(root, OTHER, rw | create), sys::SVC_EMFILE);
        eq!("EMFILE cannot truncate", open_rc(root, FILE, rw | fs::O_TRUNC), sys::SVC_EMFILE);
        check!("file unchanged by EMFILE", fs::fstat(fd.0).is_ok_and(|st| st.size == 8));
        drop(holders);
        eq!("no entry after EMFILE", open_rc(root, OTHER, ro), sys::SVC_ENOENT);

        let truncate_fd = open(root, FILE, rw | fs::O_TRUNC).map_err(|rc| ("openat trunc", rc, 0))?;
        check!("O_TRUNC empties file", fs::fstat(truncate_fd.0).is_ok_and(|st| st.size == 0));
        let large = [b'x'; fs::IO_MAX + 1];
        eq!("write capped at 4K", fs::write(truncate_fd.0, &large), fs::IO_MAX as i64);
        eq!("writev capped across vectors", fs::writev(truncate_fd.0, &[&large[..2], &large[2..]]), fs::IO_MAX as i64);
        let mut large_read = [0xFF; fs::IO_MAX + 1];
        eq!("read capped at 4K", fs::pread(truncate_fd.0, &mut large_read, 0), fs::IO_MAX as i64);
        check!("read cap preserves tail", large_read[fs::IO_MAX] == 0xFF);
        let (head, tail) = large_read.split_at_mut(2);
        tail.fill(0xFF);
        eq!("readv capped across vectors", fs::readv(fd.0, &mut [head, tail]), fs::IO_MAX as i64);
        check!("readv cap preserves tail", large_read[fs::IO_MAX] == 0xFF);
        drop(truncate_fd);
        drop(write_fd);

        // Use the raw return for close; the ordinary convenience helper only returns bool.
        let first = fs::openat(root, FILE, ro).map_err(|rc| ("open before close", rc, 0))?;
        eq!("close descriptor", sys::call(11, first, 0, 0, 0), 0);
        eq!("double close", sys::call(11, first, 0, 0, 0), sys::SVC_EBADF);
        check!("double close preserves other fd", fs::fstat(fd.0).is_ok());
        drop(fd);
        let second = open(root, FILE, ro).map_err(|rc| ("open after close", rc, 0))?;
        eq!("reuse descriptor", second.0 as i64, first as i64);
        drop(second);
        for _ in 0..256 {
            let cycle = fs::openat(root, FILE, ro).map_err(|rc| ("open in close cycle", rc, 0))?;
            eq!("close in cycle", sys::call(11, cycle, 0, 0, 0), 0);
            eq!("descriptor reused in cycle", cycle as i64, first as i64);
        }

        eq!("hard link", fs::link(FILE, LINK), 0);
        check!("unlink original", fs::unlink(FILE));
        let alias = open(root, LINK, ro).map_err(|rc| ("open remaining hard link", rc, 0))?;
        eq!("hard link keeps data", fs::read(alias.0, &mut small), 8);
        check!("hard link bytes", small == [b'x'; 8]);
        drop(alias);
        let target = open(root, OTHER, rw | create).map_err(|rc| ("create rename target", rc, 0))?;
        drop(target);
        eq!("rename replaces target", fs::rename_code(LINK, OTHER), 0);
        eq!("rename removes source", open_rc(root, LINK, ro), sys::SVC_ENOENT);
        check!("rename target has source bytes", fs::stat(OTHER).is_some_and(|st| st.size == 8192));
        Ok(())
    };

    let ok = if !fs::mkdir(DIR) {
        sys::console_write(b"[iotest] cannot create private directory\n");
        false
    } else {
        let result = test();
        for path in [FILE, LINK, OTHER] {
            let _ = fs::unlink(path);
        }
        let cleanup = fs::rmdir(DIR);
        if let Err((name, actual, expected)) = result {
            let _ = writeln!(Serial, "[iotest] {name}: got {actual}, expected {expected}");
        }
        if cleanup != 0 {
            let _ = writeln!(Serial, "[iotest] cleanup: rmdir returned {cleanup}");
        }
        result.is_ok() && cleanup == 0
    };
    sys::console_write(if ok { b"[iotest] PASS\n" } else { b"[iotest] FAIL\n" });
    ok
}

fn cmd_hwinfo(_shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    if cmd.argc != 1 {
        puts(out, "usage: hwinfo
");
        return 2;
    }
    let mut buf = [0u8; 24577];
    let n = sys::hwcap(&mut buf);
    if n <= 0 {
        puts(out, "hwinfo: cannot read hardware capabilities
");
        return 1;
    }
    out.write(&buf[..n as usize]);
    0
}

pub fn run_hwinfo_selftest() -> bool {
    let mut buf = [0u8; 24577];
    let n = sys::hwcap(&mut buf);
    let ok = n > 0 && buf[n as usize - 1] == NL &&
        buf[..n as usize].windows(20).any(|w| w.starts_with(b"101|1|supported|")) &&
        buf[..n as usize].windows(20).any(|w| w.starts_with(b"113|1|supported|")) &&
        buf[..n as usize].windows(20).any(|w| w.starts_with(b"313|3|supported|")) &&
        buf[..n as usize].windows(20).any(|w| w.starts_with(b"913|9|supported|"));
    sys::console_write(if ok { b"[hwcap] PASS
" } else { b"[hwcap] FAIL
" });
    ok
}

const NL: u8 = 10;

fn cmd_iotest(_shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    if cmd.argc != 1 {
        puts(out, "usage: iotest\n");
        return 2;
    }
    let ok = run_iotest();
    puts(out, if ok { "iotest: PASS\n" } else { "iotest: FAIL (see serial log)\n" });
    if ok { 0 } else { 1 }
}

fn cmd_dmesg(_shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let previous = cmd.argc > 1 && cmd.argv[1] == b"--previous";
    let first = if previous { 2 } else { 1 };
    let lines = match cmd.argc - first {
        0 => Some(20),
        1 => to_str(cmd.argv[first]).parse::<usize>().ok().filter(|&n| n > 0),
        _ => None,
    };
    let Some(mut lines) = lines else {
        puts(out, "usage: dmesg [--previous] [positive line count]\n");
        return 2;
    };
    let mut buf = [0u8; 32769];
    let n = sys::dmesg(&mut buf, previous);
    if n < 0 {
        puts(out, "dmesg: cannot read kernel log\n");
        return 1;
    }

    if previous && n == 0 {
        puts(out, "dmesg: no previous boot log\n");
        return 0;
    }
    let log = &buf[..n as usize];
    let mut start = 0;
    for (i, &byte) in log.iter().enumerate().rev().skip(1) {
        if byte == b'\n' {
            lines -= 1;
            if lines == 0 {
                start = i + 1;
                break;
            }
        }
    }
    for line in log[start..].split_inclusive(|&byte| byte == b'\n') {
        out.write(line);
    }
    if !log.is_empty() && !log.ends_with(b"\n") {
        putc(out, b'\n');
    }
    0
}

fn cmd_help(_shell: &mut Shell, _cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    puts(out, "nsh built-ins:\n");
    for (n, _) in BUILTINS.iter() {
        putb(out, n.as_bytes());
        putc(out, b' ');
    }
    putc(out, b'\n');
    puts(
        out,
        "Pipes (|), redirection (> >> <), command substitution $(...),\nand $VAR expansion are supported. Run `help <name>` for no detail yet.\n",
    );
    0
}

fn cmd_history(shell: &mut Shell, _cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    for i in 0..shell.history_len() {
        if let Some(line) = shell.history(i) {
            put_dec(out, (i + 1) as u64);
            putc(out, b' ');
            putb(out, line);
            putc(out, b'\n');
        }
    }
    0
}

fn cmd_true(_shell: &mut Shell, _cmd: &Cmd, _stdin: &mut Stdin, _out: &mut dyn Sink) -> i32 {
    0
}

fn cmd_false(_shell: &mut Shell, _cmd: &Cmd, _stdin: &mut Stdin, _out: &mut dyn Sink) -> i32 {
    1
}

fn cmd_whoami(_shell: &mut Shell, _cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    puts(out, "user\n");
    0
}

fn cmd_which(_shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    for k in 1..cmd.argc {
        let name = cmd.argv[k];
        if is_builtin(name) {
            putb(out, name);
            puts(out, " is a shell builtin\n");
        } else if KNOWN_APPS.iter().any(|a| a.as_bytes() == name) {
            /* The kernel seeds every built-in to /Novus/bin as a NUC file on a
             * writable root and runs that copy; on a read-only root the same
             * image runs from the kernel blob. This used to answer "/bin/",
             * a directory that does not exist anywhere in the tree. */
            putb(out, name);
            puts(out, " is ");
            puts(out, SYSAPP_DIR);
            putc(out, b'/');
            putb(out, name);
            puts(out, SYSAPP_EXT);
            putc(out, b'\n');
        } else {
            putb(out, name);
            puts(out, ": not found\n");
        }
    }
    0
}

fn cmd_touch(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    /* Nothing here was parsed as an option: every argument was a path, so
     * `touch -c /w/x` created a file literally named "-c" in the current
     * directory and then touched the real path, and `touch -q /w/x` did the
     * same instead of refusing a switch it cannot honour. Only -c/--no-create
     * is implemented: the VFS has no utime, so -a/-m/-d/-t/-r would be
     * accepted and then change nothing - refused instead of lying. */
    let mut no_create = false;
    let mut paths: [&[u8]; MAX_ARGS] = [&[]; MAX_ARGS];
    let mut pc = 0;
    let mut opts_done = false;
    for k in 1..cmd.argc {
        let a = cmd.argv[k];
        if !opts_done && a == b"--" {
            opts_done = true;
        } else if !opts_done && a.len() > 1 && a[0] == b'-' {
            if a == b"--no-create" {
                no_create = true;
                continue;
            }
            if a.starts_with(b"--") {
                puts(out, "touch: unrecognized option '");
                putb(out, a);
                puts(out, "'\n");
                return 1;
            }
            for &f in &a[1..] {
                match f {
                    b'c' => no_create = true,
                    _ => {
                        puts(out, "touch: invalid option -- '");
                        putc(out, f);
                        puts(out, "'\n");
                        return 1;
                    }
                }
            }
        } else if pc < MAX_ARGS {
            paths[pc] = a;
            pc += 1;
        }
    }
    /* Zero operands used to return 0 silently - same shape as the `rm` bug:
     * a script that expanded its file list to nothing believed it had
     * touched something. */
    if pc == 0 {
        puts(out, "touch: missing file operand\n");
        return 1;
    }
    let mut status = 0;
    for pi in 0..pc {
        let a = paths[pi];
        let mut abs = [0u8; PATH_MAX];
        let n = shell.abs_path(a, &mut abs);
        let ap = to_str(&abs[..n]);
        /* Two defects lived in the one-liner that used to be here. First, an
         * existing path was opened only to prove it exists and the descriptor
         * was never closed: the task table holds TASK_FD_MAX entries and the
         * shell never exits, so thirteen touches in a row left every later
         * redirect and even `ls` failing with "cannot open". Second, a
         * directory opened just as happily and got a success, while GNU touch
         * refuses it. Stat first: nothing to update on a file that already
         * exists, and the create path closes the descriptor it opens. */
        match fs::stat(ap) {
            Some(st) => {
                if st.mode == fs::MODE_DIR {
                    puts(out, "touch: ");
                    putb(out, a);
                    puts(out, ": is a directory\n");
                    status = 1;
                }
            }
            None => {
                if no_create {
                    continue;
                }
                match fs::openat(fs::AT_FDCWD, ap, fs::O_WRONLY | fs::O_CREAT) {
                    Ok(fd) => { fs::close(fd); }
                    Err(_) => {
                        puts(out, "touch: cannot touch '");
                        putb(out, a);
                        puts(out, "'\n");
                        status = 1;
                    }
                }
            }
        }
    }
    status
}

/* Word counting has to survive chunk boundaries: files are read one 4 KiB
 * block at a time, so `in_word` must carry over or every block boundary
 * would invent one extra word. */
#[derive(Default)]
struct WcCount {
    lines: u64,
    words: u64,
    bytes: u64,
    in_word: bool,
}

impl WcCount {
    fn feed(&mut self, b: &[u8]) {
        for &c in b.iter() {
            self.bytes += 1;
            if c == b'\n' {
                self.lines += 1;
            }
            if c == b' ' || c == b'\t' || c == b'\n' || c == b'\r' {
                self.in_word = false;
            } else if !self.in_word {
                self.words += 1;
                self.in_word = true;
            }
        }
    }
}

#[derive(Clone, Copy)]
struct WcSel {
    lines: bool,
    words: bool,
    bytes: bool,
}

fn print_wc_line(out: &mut dyn Sink, c: &WcCount, sel: WcSel, name: Option<&[u8]>) {
    let mut first = true;
    if sel.lines {
        put_dec(out, c.lines);
        first = false;
    }
    if sel.words {
        if !first {
            putc(out, b' ');
        }
        put_dec(out, c.words);
        first = false;
    }
    if sel.bytes {
        if !first {
            putc(out, b' ');
        }
        put_dec(out, c.bytes);
    }
    if let Some(n) = name {
        putc(out, b' ');
        putb(out, n);
    }
    putc(out, b'\n');
}

/* `wc -l` is the way everyone asks "how many lines is this", but the command
 * had no option handling at all: `-l` fell through to the file loop and came
 * back as "no such file". Accept `-l`, `-w`, `-c` and their combinations; the
 * first flag seen turns the default all-three report into a selection.
 *
 * `--` ends the options, as in every other nsh command that parses switches:
 * without it `wc -l -- log` tried to open an operand literally named "--",
 * printed "wc: --: no such file" and exited 1 after counting the real file, so
 * a correct invocation looked like a failure to any `&&` chain.
 *
 * An unknown switch used to be skipped here (`ok = false; continue;`), which
 * dropped it back into the operand loop: `wc -x log` answered
 * "wc: -x: no such file" and then counted the file anyway, so a typo looked
 * like a missing file. Refuse it the way `grep` does instead. A lone "-" is
 * not a switch: it is the operand that names standard input. */
fn parse_wc_flags(cmd: &Cmd, out: &mut dyn Sink) -> Result<(WcSel, u64), i32> {
    let mut sel = WcSel { lines: true, words: true, bytes: true };
    let mut mask = 0u64;
    let mut explicit = false;
    for k in 1..cmd.argc.min(64) {
        let a = cmd.argv[k];
        if a == b"--" {
            mask |= 1u64 << k;
            break;
        }
        if a.len() < 2 || a[0] != b'-' {
            continue;
        }
        let (mut l, mut w, mut c) = (false, false, false);
        for &ch in a[1..].iter() {
            match ch {
                b'l' => l = true,
                b'w' => w = true,
                b'c' => c = true,
                _ => {
                    bad_option(out, b"wc", ch, WC_USAGE);
                    return Err(2);
                }
            }
        }
        mask |= 1u64 << k;
        if !explicit {
            sel = WcSel { lines: false, words: false, bytes: false };
            explicit = true;
        }
        sel.lines |= l;
        sel.words |= w;
        sel.bytes |= c;
    }
    Ok((sel, mask))
}

const WC_USAGE: &[u8] = b"usage: wc [-l] [-w] [-c] [file...]\n";

/// `<cmd>: invalid option -- 'x'` followed by the usage line, which is how
/// `grep` already answers a switch it does not know.
fn bad_option(out: &mut dyn Sink, cmd: &[u8], ch: u8, usage: &[u8]) {
    putb(out, cmd);
    puts(out, ": invalid option -- '");
    putc(out, ch);
    puts(out, "'\n");
    out.write(usage);
}

/// Was argument `k` consumed as an option (so it is not an operand)?
fn arg_is_opt(mask: u64, k: usize) -> bool {
    k < 64 && mask & (1u64 << k) != 0
}

fn cmd_wc(shell: &mut Shell, cmd: &Cmd, stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let (sel, opt_mask) = match parse_wc_flags(cmd, out) {
        Ok(v) => v,
        Err(code) => return code,
    };
    let mut any_file = false;
    for k in 1..cmd.argc {
        if !arg_is_opt(opt_mask, k) {
            any_file = true;
            break;
        }
    }
    if !any_file {
        let mut c = WcCount::default();
        let mut buf = [0u8; fs::IO_MAX];
        loop {
            let r = stdin.read(&mut buf);
            if r == 0 {
                break;
            }
            c.feed(&buf[..r]);
        }
        print_wc_line(out, &c, sel, None);
        return 0;
    }
    let mut status = 0;
    let mut total = WcCount::default();
    let mut files = 0u32;
    for k in 1..cmd.argc {
        if arg_is_opt(opt_mask, k) {
            continue;
        }
        let a = cmd.argv[k];
        /* `cat log | wc -` is how everyone spells "count what came down the
         * pipe"; the "-" used to be opened as a file and answered
         * "wc: -: no such file" with exit 1. */
        if a == b"-" {
            let mut c = WcCount::default();
            let mut buf = [0u8; fs::IO_MAX];
            loop {
                let r = stdin.read(&mut buf);
                if r == 0 {
                    break;
                }
                c.feed(&buf[..r]);
            }
            files += 1;
            total.lines += c.lines;
            total.words += c.words;
            total.bytes += c.bytes;
            print_wc_line(out, &c, sel, Some(b"-"));
            continue;
        }
        let mut abs = [0u8; PATH_MAX];
        let n = shell.abs_path(a, &mut abs);
        let ap = to_str(&abs[..n]);
        /* `wc` used to hand every file to a single 4 KiB buffer: a 20 KiB log
         * was reported as 4096 bytes with the line/word counts of its first
         * block, and a missing file came out as an empty one with exit 0. */
        let fd = match fs::open(ap, false) {
            Some(f) => f,
            None => {
                puts(out, "wc: ");
                putb(out, a);
                puts(out, ": no such file\n");
                status = 1;
                continue;
            }
        };
        let mut c = WcCount::default();
        let mut buf = [0u8; fs::IO_MAX];
        loop {
            let r = fs::read(fd, &mut buf);
            if r < 0 {
                puts(out, "wc: ");
                putb(out, a);
                puts(out, ": read error\n");
                status = 1;
                break;
            }
            if r == 0 {
                break;
            }
            c.feed(&buf[..r as usize]);
        }
        fs::close(fd);
        files += 1;
        total.lines += c.lines;
        total.words += c.words;
        total.bytes += c.bytes;
        print_wc_line(out, &c, sel, Some(a));
    }
    if files > 1 {
        print_wc_line(out, &total, sel, Some(b"total"));
    }
    status
}

/// Offset of the first byte of the last `lines` lines of `data`.
///
/// A file that ends in a newline has one more line terminator than it has
/// lines, so the terminating newline of the final line is not counted as the
/// separator in front of a line that does not exist.
fn tail_start(data: &[u8], lines: usize) -> usize {
    if data.is_empty() || lines == 0 {
        return data.len();
    }
    let trailing = data[data.len() - 1] == b'\n';
    let target = lines + usize::from(trailing);
    let mut seen = 0usize;
    let mut i = data.len();
    while i > 0 {
        i -= 1;
        if data[i] == b'\n' {
            seen += 1;
            if seen == target {
                return i + 1;
            }
        }
    }
    0
}

/* Only the stdin payload is printed from memory here (a pipe hands over at
 * most one block), and the old version kept line starts in a fixed
 * 256-entry table, so `head -n 300` of a long log silently stopped at 256
 * lines. Find the bounds by scanning instead. */
/// Offset of the (1-based) `n`th line of `data`, i.e. where `tail -n +N`
/// starts. A buffer that does not hold that many lines yields its length, so
/// the caller prints nothing instead of repeating the last line.
fn line_start(data: &[u8], n: usize) -> usize {
    if n <= 1 {
        return 0;
    }
    let mut seen = 0usize;
    for (i, &b) in data.iter().enumerate() {
        if b == b'\n' {
            seen += 1;
            if seen == n - 1 {
                return i + 1;
            }
        }
    }
    data.len()
}

/* `head -c N` / `tail -c N`: first / last N bytes. Line counting answers "how
 * many records", but a log tail is often asked for in bytes, and both commands
 * refused `-c` outright. The byte paths below are the streaming forms of the
 * line paths: `head` stops after N bytes, `tail` seeks to size-N.
 *
 * The signed spellings are the ones a log reader actually needs and neither
 * command could express: `head -c -N` / `head -n -N` drop a trailer ("all but
 * the last N"), and `tail -c +N` / `tail -n +N` start at a known offset, which
 * is how a script resumes after the part it has already read. */
#[derive(Clone, Copy)]
enum ByteLimit {
    First(usize),
    AllBut(usize),
}

#[derive(Clone, Copy)]
enum ByteFrom {
    Last(usize),
    From(usize),
}

/// Read a stream into `buf` until it fills up or the writer closes; returns
/// how much landed in the buffer. Input longer than the buffer is cut.
fn slurp(stdin: &mut Stdin, buf: &mut [u8]) -> usize {
    let mut n = 0usize;
    loop {
        let r = stdin.read(&mut buf[n..]);
        if r == 0 {
            break;
        }
        n += r;
        if n == buf.len() {
            break;
        }
    }
    n
}

fn head_file_bytes(shell: &Shell, path: &[u8], lim: ByteLimit, out: &mut dyn Sink) -> i32 {
    let mut abs = [0u8; PATH_MAX];
    let n = shell.abs_path(path, &mut abs);
    if n == 0 {
        puts(out, "head: bad path\n");
        return 1;
    }
    let fd = match fs::open(to_str(&abs[..n]), false) {
        Some(f) => f,
        None => {
            puts(out, "head: ");
            putb(out, path);
            puts(out, ": no such file\n");
            return 1;
        }
    };
    let limit = match lim {
        ByteLimit::First(v) => v as u64,
        ByteLimit::AllBut(v) => match fs::lseek(fd, 0, fs::SEEK_END) {
            size if size >= 0 => (size as u64).saturating_sub(v as u64),
            _ => 0,
        },
    };
    if fs::lseek(fd, 0, fs::SEEK_SET) < 0 {
        fs::close(fd);
        puts(out, "head: seek error\n");
        return 1;
    }
    let status = dump_prefix(fd, limit as usize, out, b"head", path);
    fs::close(fd);
    status
}

fn head_stream_bytes(stdin: &mut Stdin, lim: ByteLimit, out: &mut dyn Sink) -> i32 {
    match lim {
        ByteLimit::First(0) => 0,
        ByteLimit::First(bytes) => {
            let mut buf = [0u8; fs::IO_MAX];
            let mut left = bytes;
            while left > 0 {
                let want = left.min(buf.len());
                let r = stdin.read(&mut buf[..want]);
                if r == 0 {
                    break;
                }
                out.write(&buf[..r]);
                left -= r;
            }
            0
        }
        /* "All but the last N" is only decidable once the input ends, so the
         * stream is materialised - at most SPILL_RAM, like `tail` on a stream. */
        ByteLimit::AllBut(bytes) => {
            let mut buf = [0u8; super::SPILL_RAM];
            let n = slurp(stdin, &mut buf);
            out.write(&buf[..n.saturating_sub(bytes)]);
            0
        }
    }
}

fn tail_file_bytes(shell: &Shell, path: &[u8], from: ByteFrom, out: &mut dyn Sink) -> i32 {
    let mut abs = [0u8; PATH_MAX];
    let n = shell.abs_path(path, &mut abs);
    if n == 0 {
        puts(out, "tail: bad path\n");
        return 1;
    }
    let fd = match fs::open(to_str(&abs[..n]), false) {
        Some(f) => f,
        None => {
            puts(out, "tail: ");
            putb(out, path);
            puts(out, ": no such file\n");
            return 1;
        }
    };
    let status = tail_fd_bytes(fd, from, out);
    fs::close(fd);
    status
}

fn tail_fd_bytes(fd: u64, from: ByteFrom, out: &mut dyn Sink) -> i32 {
    let size = match fs::lseek(fd, 0, fs::SEEK_END) {
        v if v >= 0 => v as u64,
        _ => return 0,
    };
    let start = match from {
        ByteFrom::Last(bytes) => size.saturating_sub(bytes as u64),
        /* `+N` counts from one, like every other line/byte number here. */
        ByteFrom::From(nth) => (nth as u64).saturating_sub(1).min(size),
    };
    if start >= size {
        return 0;
    }
    if fs::lseek(fd, start as i64, fs::SEEK_SET) < 0 {
        puts(out, "tail: seek error\n");
        return 1;
    }
    dump_fd(fd, out, b"tail")
}

fn tail_stream_bytes(stdin: &mut Stdin, from: ByteFrom, out: &mut dyn Sink) -> i32 {
    if let Some(fd) = stdin.fd() {
        return tail_fd_bytes(fd, from, out);
    }
    let mut buf = [0u8; super::SPILL_RAM];
    let n = slurp(stdin, &mut buf);
    let start = match from {
        ByteFrom::Last(bytes) => n.saturating_sub(bytes),
        ByteFrom::From(nth) => nth.saturating_sub(1).min(n),
    };
    out.write(&buf[start..n]);
    0
}

/// Copy at most `bytes` bytes of an open descriptor to `out`.
fn dump_prefix(fd: u64, bytes: usize, out: &mut dyn Sink, name: &[u8], path: &[u8]) -> i32 {
    let mut buf = [0u8; fs::IO_MAX];
    let mut left = bytes;
    while left > 0 {
        let want = left.min(buf.len());
        let r = fs::read(fd, &mut buf[..want]);
        if r < 0 {
            putb(out, name);
            puts(out, ": ");
            putb(out, path);
            puts(out, ": read error\n");
            return 1;
        }
        if r == 0 {
            break;
        }
        out.write(&buf[..r as usize]);
        left -= r as usize;
    }
    0
}

/// Copy an open descriptor from its current offset to the end.
fn dump_fd(fd: u64, out: &mut dyn Sink, name: &[u8]) -> i32 {
    let mut buf = [0u8; fs::IO_MAX];
    loop {
        let r = fs::read(fd, &mut buf);
        if r < 0 {
            putb(out, name);
            puts(out, ": read error\n");
            return 1;
        }
        if r == 0 {
            return 0;
        }
        out.write(&buf[..r as usize]);
    }
}

/* `-n` accepts both the glued form (`-n3`) and the split one (`-n 3`), and the
 * historical bare form (`-3`). Without the bare form `head -3 file` parsed
 * `-3` as a file name: it printed "head: -3: no such file" and then dumped the
 * default ten lines of the real file, so the count the user asked for was
 * silently replaced by ten.
 *
 * The result tells the caller *why* it did not get a count: `head -n` with
 * nothing after it, and `head -n abc`, both used to fall through to the operand
 * loop and be reported as missing files. */
enum NOpt<'a> {
    Count(usize, usize),
    Missing,
    Bad(&'a [u8]),
    NotOpt,
}

fn n_option<'a>(cmd: &Cmd<'a>, k: usize) -> NOpt<'a> {
    let count = |b: &[u8]| -> Option<usize> {
        if b.is_empty() {
            return None;
        }
        let mut v = 0usize;
        for &c in b.iter() {
            if !c.is_ascii_digit() {
                return None;
            }
            v = v * 10 + (c - b'0') as usize;
        }
        Some(v)
    };
    let a = cmd.argv[k];
    if a.len() < 2 || a[0] != b'-' {
        return NOpt::NotOpt;
    }
    if a[1] != b'n' {
        return match count(&a[1..]) {
            Some(v) => NOpt::Count(v, 1),
            None => NOpt::NotOpt,
        };
    }
    if a.len() > 2 {
        return match count(&a[2..]) {
            Some(v) => NOpt::Count(v, 1),
            None => NOpt::Bad(&a[2..]),
        };
    }
    if k + 1 >= cmd.argc {
        return NOpt::Missing;
    }
    match count(cmd.argv[k + 1]) {
        Some(v) => NOpt::Count(v, 2),
        None => NOpt::Bad(cmd.argv[k + 1]),
    }
}

/* `head`/`tail` could only count lines, so `tail -c 200 access.log` looked for
 * a file called "-c" and then dumped ten lines of the log: the byte count a
 * user needs for a log tail was silently replaced by a line count. Track which
 * unit was asked for; the last of `-n`/`-c` wins, as in GNU.
 *
 * A count may also carry a sign. `head` reads a minus as "all but the last N"
 * and `tail` reads a plus as "start at N", which is how a script resumes where
 * it stopped reading. The sign that means nothing for the command at hand is
 * refused instead of being dropped: `head -c +5` and `head -c 5` differ in
 * which end of the file survives, so guessing is worse than an error. */
#[derive(Clone, Copy, PartialEq)]
enum Sign {
    Plain,
    Plus,
    Minus,
}

#[derive(Clone, Copy)]
enum HTMode {
    Lines(usize),
    Bytes(usize),
    LinesFrom(usize),
    LinesAllBut(usize),
    BytesFrom(usize),
    BytesAllBut(usize),
}

/// `[+-]?digits`. An empty tail, a letter, or a sign in the middle is not a
/// count and stays an error.
fn signed_num(b: &[u8]) -> Option<(Sign, usize)> {
    let (sign, digits) = match b.first() {
        Some(b'+') => (Sign::Plus, &b[1..]),
        Some(b'-') => (Sign::Minus, &b[1..]),
        _ => (Sign::Plain, b),
    };
    if digits.is_empty() {
        return None;
    }
    let mut v = 0usize;
    for &c in digits.iter() {
        if !c.is_ascii_digit() {
            return None;
        }
        v = v * 10 + (c - b'0') as usize;
    }
    Some((sign, v))
}

/// One recognised count option. `Missing`/`Bad` carry the switch letter so the
/// diagnostic can name the right unit (`-c` counts bytes, `-n` lines); `raw`
/// keeps the spelled count so a refused sign is echoed back verbatim.
enum COpt<'a> {
    Count {
        sign: Sign,
        unit: u8,
        v: usize,
        span: usize,
        raw: &'a [u8],
    },
    Missing(u8),
    Bad(u8, &'a [u8]),
    NotOpt,
}

fn count_option<'a>(cmd: &Cmd<'a>, k: usize) -> COpt<'a> {
    let a = cmd.argv[k];
    if a.len() < 2 || a[0] != b'-' {
        return COpt::NotOpt;
    }
    let kind = a[1];
    if kind != b'n' && kind != b'c' {
        /* Bare `-3` is the historical lines form. */
        return match signed_num(&a[1..]) {
            Some((sign, v)) => COpt::Count { sign, unit: b'n', v, span: 1, raw: &a[1..] },
            None => COpt::NotOpt,
        };
    }
    if a.len() > 2 {
        return match signed_num(&a[2..]) {
            Some((sign, v)) => COpt::Count { sign, unit: kind, v, span: 1, raw: &a[2..] },
            None => COpt::Bad(kind, &a[2..]),
        };
    }
    if k + 1 >= cmd.argc {
        return COpt::Missing(kind);
    }
    let raw = cmd.argv[k + 1];
    match signed_num(raw) {
        Some((sign, v)) => COpt::Count { sign, unit: kind, v, span: 2, raw },
        None => COpt::Bad(kind, raw),
    }
}

/// Map a parsed count onto the command's mode, refusing the one sign it has no
/// meaning for: `head` only reads `-`, `tail` only reads `+`, and the unsigned
/// form means "the last N" for `tail` and "the first N" for `head`.
fn mode_from(tail: bool, unit: u8, sign: Sign, v: usize) -> Option<HTMode> {
    let bytes = unit == b'c';
    match (tail, bytes, sign) {
        (false, false, Sign::Plain) => Some(HTMode::Lines(v)),
        (false, false, Sign::Minus) => Some(HTMode::LinesAllBut(v)),
        (false, true, Sign::Plain) => Some(HTMode::Bytes(v)),
        (false, true, Sign::Minus) => Some(HTMode::BytesAllBut(v)),
        (true, false, Sign::Plus) => Some(HTMode::LinesFrom(v)),
        (true, true, Sign::Plus) => Some(HTMode::BytesFrom(v)),
        (true, false, _) => Some(HTMode::Lines(v)),
        (true, true, _) => Some(HTMode::Bytes(v)),
        _ => None,
    }
}

/* `head`/`tail` used to read each file through one 4 KiB buffer, so both
 * commands only ever answered about the first block: `tail -n 3` of a 20 KiB
 * log printed lines from the head of the file and called it done. Stream the
 * file instead - `head` stops as soon as it has enough lines, `tail` walks
 * back from the end in blocks to find its start offset first. */
#[derive(Clone, Copy)]
enum LineLimit {
    First(usize),
    AllBut(usize),
}

#[derive(Clone, Copy)]
enum LineFrom {
    Last(usize),
    From(usize),
}

/// Byte offset of the first byte of the last `lines` lines of a `size`-byte
/// file behind `fd`, or the size when `lines` is zero. Shared: `tail` starts
/// printing there, and `head -n -N` stops there.
fn tail_start_fd(fd: u64, size: u64, lines: usize) -> u64 {
    if lines == 0 {
        return size;
    }
    if size == 0 {
        return 0;
    }
    // A trailing newline closes the last line; it does not open a new one.
    let mut trailing = false;
    if fs::lseek(fd, -1, fs::SEEK_END) >= 0 {
        let mut one = [0u8; 1];
        if fs::read(fd, &mut one) == 1 && one[0] == b'\n' {
            trailing = true;
        }
    }
    let target = lines + usize::from(trailing);
    let mut buf = [0u8; fs::IO_MAX];
    let mut pos = size;
    let mut seen = 0usize;
    while pos > 0 {
        let chunk = (pos.min(fs::IO_MAX as u64)) as usize;
        let base = pos - chunk as u64;
        if fs::lseek(fd, base as i64, fs::SEEK_SET) < 0 {
            return 0;
        }
        let mut got = 0usize;
        while got < chunk {
            let r = fs::read(fd, &mut buf[got..chunk]);
            if r <= 0 {
                break;
            }
            got += r as usize;
        }
        let mut i = got;
        while i > 0 {
            i -= 1;
            if buf[i] == b'\n' {
                seen += 1;
                if seen == target {
                    return base + i as u64 + 1;
                }
            }
        }
        pos = base;
    }
    0
}

/// Byte offset of the 1-based `n`th line of the file behind `fd`. `None` means
/// the file holds fewer lines, so `tail -n +N` has nothing to print.
fn line_start_fd(fd: u64, n: usize) -> Option<u64> {
    if n <= 1 {
        return Some(0);
    }
    if fs::lseek(fd, 0, fs::SEEK_SET) < 0 {
        return None;
    }
    let mut buf = [0u8; fs::IO_MAX];
    let mut base = 0u64;
    let mut seen = 0usize;
    loop {
        let r = fs::read(fd, &mut buf);
        if r <= 0 {
            return None;
        }
        for (i, &b) in buf[..r as usize].iter().enumerate() {
            if b == b'\n' {
                seen += 1;
                if seen == n - 1 {
                    return Some(base + i as u64 + 1);
                }
            }
        }
        base += r as u64;
    }
}

fn head_file(shell: &Shell, path: &[u8], lim: LineLimit, out: &mut dyn Sink) -> i32 {
    let mut abs = [0u8; PATH_MAX];
    let n = shell.abs_path(path, &mut abs);
    if n == 0 {
        puts(out, "head: bad path\n");
        return 1;
    }
    let ap = to_str(&abs[..n]);
    let fd = match fs::open(ap, false) {
        Some(f) => f,
        None => {
            puts(out, "head: ");
            putb(out, path);
            puts(out, ": no such file\n");
            return 1;
        }
    };
    let status = match lim {
        LineLimit::AllBut(lines) => match fs::lseek(fd, 0, fs::SEEK_END) {
            size if size >= 0 => {
                let stop = tail_start_fd(fd, size as u64, lines);
                if fs::lseek(fd, 0, fs::SEEK_SET) < 0 {
                    puts(out, "head: seek error\n");
                    1
                } else {
                    dump_prefix(fd, stop as usize, out, b"head", path)
                }
            }
            _ => {
                puts(out, "head: seek error\n");
                1
            }
        },
        LineLimit::First(lines) => {
            let mut buf = [0u8; fs::IO_MAX];
            let mut seen = 0usize;
            let mut status = 0;
            while seen < lines {
                let r = fs::read(fd, &mut buf);
                if r < 0 {
                    puts(out, "head: ");
                    putb(out, path);
                    puts(out, ": read error\n");
                    status = 1;
                    break;
                }
                if r == 0 {
                    break;
                }
                let n = r as usize;
                let mut end = n;
                for i in 0..n {
                    if buf[i] == b'\n' {
                        seen += 1;
                        if seen == lines {
                            end = i + 1;
                            break;
                        }
                    }
                }
                out.write(&buf[..end]);
                if seen >= lines {
                    break;
                }
            }
            status
        }
    };
    fs::close(fd);
    status
}

fn tail_file(shell: &Shell, path: &[u8], from: LineFrom, out: &mut dyn Sink) -> i32 {
    let mut abs = [0u8; PATH_MAX];
    let n = shell.abs_path(path, &mut abs);
    if n == 0 {
        puts(out, "tail: bad path\n");
        return 1;
    }
    let ap = to_str(&abs[..n]);
    let fd = match fs::open(ap, false) {
        Some(f) => f,
        None => {
            puts(out, "tail: ");
            putb(out, path);
            puts(out, ": no such file\n");
            return 1;
        }
    };
    let status = tail_fd(fd, from, out);
    fs::close(fd);
    status
}

/// Last `lines` lines, or everything from line `n` on, of an open file. Split
/// out of [`tail_file`] so `tail` can run on the descriptor a pipeline stage
/// left behind, instead of on the 4 KiB slice its stdin used to be.
fn tail_fd(fd: u64, from: LineFrom, out: &mut dyn Sink) -> i32 {
    let size = match fs::lseek(fd, 0, fs::SEEK_END) {
        v if v >= 0 => v as u64,
        _ => 0,
    };
    let start = match from {
        LineFrom::Last(lines) => tail_start_fd(fd, size, lines),
        LineFrom::From(n) => match line_start_fd(fd, n) {
            Some(s) => s,
            None => return 0,
        },
    };
    if start >= size {
        return 0;
    }
    if fs::lseek(fd, start as i64, fs::SEEK_SET) < 0 {
        puts(out, "tail: seek error\n");
        return 1;
    }
    dump_fd(fd, out, b"tail")
}

/// The first `lines` lines of a stream, read in chunks so a long input is only
/// pulled as far as the last line that gets printed, or everything except the
/// last `lines` lines, which can only be decided at end of input.
fn head_stream(stdin: &mut Stdin, lim: LineLimit, out: &mut dyn Sink) -> i32 {
    match lim {
        LineLimit::First(0) => 0,
        LineLimit::First(lines) => {
            let mut buf = [0u8; fs::IO_MAX];
            let mut seen = 0usize;
            loop {
                let r = stdin.read(&mut buf);
                if r == 0 {
                    break;
                }
                let mut end = r;
                for i in 0..r {
                    if buf[i] == b'\n' {
                        seen += 1;
                        if seen == lines {
                            end = i + 1;
                            break;
                        }
                    }
                }
                out.write(&buf[..end]);
                if seen >= lines {
                    break;
                }
            }
            0
        }
        LineLimit::AllBut(lines) => {
            let mut buf = [0u8; super::SPILL_RAM];
            let n = slurp(stdin, &mut buf);
            let stop = tail_start(&buf[..n], lines);
            out.write(&buf[..stop]);
            0
        }
    }
}

/* Options are scanned here once for both `head` and `tail`; the returned mask
 * marks the argument positions that were taken as options, so the caller only
 * walks real operands.
 *
 * `--` ends the options. Neither command knew it: `head -n 2 -- log` opened an
 * operand called "--", printed "head: --: no such file" and still dumped the
 * file, so a correct invocation exited 1 and broke the `&&` chain. A second
 * `-n` overrides the first instead of being read as a file name, which is what
 * GNU head/tail do.
 *
 * A switch the command does not have is refused (`head -q log` used to grep
 * the file list for a file named "-q"), and `-n` without a usable count is a
 * usage error rather than another missing file. */
fn head_tail_opts(cmd: &Cmd, name: &[u8], mode: &mut HTMode, out: &mut dyn Sink) -> Result<u64, i32> {
    let usage: &[u8] = if name == b"head" { HEAD_USAGE } else { TAIL_USAGE };
    let mut mask = 0u64;
    let mut k = 1usize;
    while k < cmd.argc.min(64) {
        let a = cmd.argv[k];
        if a == b"--" {
            mask |= 1u64 << k;
            break;
        }
        match count_option(cmd, k) {
            COpt::Count { sign, unit, v, span, raw } => {
                let Some(m) = mode_from(name == b"tail", unit, sign, v) else {
                    /* The sign is spelled but meaningless here (`head -c +5`):
                     * name it instead of silently printing the other end. */
                    bad_count(out, name, unit, Some(raw), usage);
                    return Err(2);
                };
                *mode = m;
                for j in k..(k + span).min(64) {
                    mask |= 1u64 << j;
                }
                k += span;
            }
            COpt::Missing(kind) => {
                bad_count(out, name, kind, None, usage);
                return Err(2);
            }
            COpt::Bad(kind, bad) => {
                bad_count(out, name, kind, Some(bad), usage);
                return Err(2);
            }
            COpt::NotOpt => {
                /* A lone "-" is an operand (standard input), not a switch. */
                if a.len() > 1 && a[0] == b'-' {
                    bad_option(out, name, a[1], usage);
                    return Err(2);
                }
                break;
            }
        }
    }
    Ok(mask)
}

const HEAD_USAGE: &[u8] = b"usage: head [-n N|-c N|-N] [file...]\n";
const TAIL_USAGE: &[u8] = b"usage: tail [-n N|-c N|-N] [file...]\n";

fn bad_count(out: &mut dyn Sink, name: &[u8], kind: u8, bad: Option<&[u8]>, usage: &[u8]) {
    match bad {
        Some(b) => {
            putb(out, name);
            puts(out, if kind == b'c' {
                ": invalid number of bytes: '"
            } else {
                ": invalid number of lines: '"
            });
            putb(out, b);
            puts(out, "'\n");
        }
        None => {
            putb(out, name);
            puts(out, ": option requires an argument -- '");
            putc(out, kind);
            puts(out, "'\n");
        }
    }
    out.write(usage);
}

fn cmd_head(shell: &mut Shell, cmd: &Cmd, stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut mode = HTMode::Lines(10);
    let opt_mask = match head_tail_opts(cmd, b"head", &mut mode, out) {
        Ok(m) => m,
        Err(code) => return code,
    };
    let mut any_file = false;
    for k in 1..cmd.argc {
        if !arg_is_opt(opt_mask, k) {
            any_file = true;
            break;
        }
    }
    if !any_file {
        return head_run(shell, b"-", mode, stdin, out);
    }
    let mut status = 0;
    for k in 1..cmd.argc {
        if arg_is_opt(opt_mask, k) {
            continue;
        }
        /* "-" is the operand that names standard input, so `cat log | head -`
         * works instead of opening a file called "-". */
        status |= head_run(shell, cmd.argv[k], mode, stdin, out);
    }
    status
}

/// Run one `head` operand (`-` = standard input) in the mode the options asked
/// for, so the four ways of counting are written once instead of per operand.
fn head_run(shell: &Shell, path: &[u8], mode: HTMode, stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let file = path != b"-";
    match mode {
        HTMode::Lines(n) => {
            if file {
                head_file(shell, path, LineLimit::First(n), out)
            } else {
                head_stream(stdin, LineLimit::First(n), out)
            }
        }
        HTMode::LinesAllBut(n) => {
            if file {
                head_file(shell, path, LineLimit::AllBut(n), out)
            } else {
                head_stream(stdin, LineLimit::AllBut(n), out)
            }
        }
        HTMode::Bytes(n) => {
            if file {
                head_file_bytes(shell, path, ByteLimit::First(n), out)
            } else {
                head_stream_bytes(stdin, ByteLimit::First(n), out)
            }
        }
        HTMode::BytesAllBut(n) => {
            if file {
                head_file_bytes(shell, path, ByteLimit::AllBut(n), out)
            } else {
                head_stream_bytes(stdin, ByteLimit::AllBut(n), out)
            }
        }
        /* `+` is refused while the options are parsed, so these cannot arrive. */
        HTMode::LinesFrom(_) | HTMode::BytesFrom(_) => 0,
    }
}

fn cmd_tail(shell: &mut Shell, cmd: &Cmd, stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut mode = HTMode::Lines(10);
    let opt_mask = match head_tail_opts(cmd, b"tail", &mut mode, out) {
        Ok(m) => m,
        Err(code) => return code,
    };
    let mut any_file = false;
    for k in 1..cmd.argc {
        if !arg_is_opt(opt_mask, k) {
            any_file = true;
            break;
        }
    }
    if !any_file {
        return tail_run(shell, b"-", mode, stdin, out);
    }
    let mut status = 0;
    for k in 1..cmd.argc {
        if arg_is_opt(opt_mask, k) {
            continue;
        }
        status |= tail_run(shell, cmd.argv[k], mode, stdin, out);
    }
    status
}

fn tail_run(shell: &Shell, path: &[u8], mode: HTMode, stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let file = path != b"-";
    match mode {
        HTMode::Lines(n) => {
            if file {
                tail_file(shell, path, LineFrom::Last(n), out)
            } else {
                tail_stream(stdin, LineFrom::Last(n), out)
            }
        }
        HTMode::LinesFrom(n) => {
            if file {
                tail_file(shell, path, LineFrom::From(n), out)
            } else {
                tail_stream(stdin, LineFrom::From(n), out)
            }
        }
        HTMode::Bytes(n) => {
            if file {
                tail_file_bytes(shell, path, ByteFrom::Last(n), out)
            } else {
                tail_stream_bytes(stdin, ByteFrom::Last(n), out)
            }
        }
        HTMode::BytesFrom(n) => {
            if file {
                tail_file_bytes(shell, path, ByteFrom::From(n), out)
            } else {
                tail_stream_bytes(stdin, ByteFrom::From(n), out)
            }
        }
        /* `-` is folded into the unsigned form while the options are parsed. */
        HTMode::LinesAllBut(_) | HTMode::BytesAllBut(_) => 0,
    }
}

/// The last `lines` lines of whatever is on standard input, or everything from
/// line `n` on: a pipeline stage hands over an open file, which is scanned in
/// place. Only a memory stream (`< file` too small to spill, or no scratch
/// space) is materialised, and then it is at most SPILL_RAM.
fn tail_stream(stdin: &mut Stdin, from: LineFrom, out: &mut dyn Sink) -> i32 {
    if let Some(fd) = stdin.fd() {
        return tail_fd(fd, from, out);
    }
    let mut buf = [0u8; super::SPILL_RAM];
    let n = slurp(stdin, &mut buf);
    let data = &buf[..n];
    let start = match from {
        LineFrom::Last(lines) => tail_start(data, lines),
        LineFrom::From(line) => line_start(data, line),
    };
    out.write(&data[start..]);
    0
}

/* Guard against a pathological or cyclic tree; the apps' stack is up to
 * 4 MiB (NUC_STACK_MAX), so this is far above anything real. */
const TREE_MAX_DEPTH: usize = 64;

fn tree_walk(shell: &Shell, ap: &str, path: &[u8], depth: usize, out: &mut dyn Sink, status: &mut i32) {
    // Indentation.
    for _ in 0..depth {
        puts(out, "  ");
    }
    putb(out, if depth == 0 { path } else {
        let mut i = path.len();
        while i > 0 && path[i - 1] != b'/' {
            i -= 1;
        }
        &path[i..]
    });
    putc(out, b'\n');
    if depth >= TREE_MAX_DEPTH {
        for _ in 0..=depth {
            puts(out, "  ");
        }
        puts(out, "... depth limit\n");
        *status = 1;
        return;
    }
    let Some(st) = fs::stat(ap) else {
        dir_error(out, "tree", path, "cannot stat");
        *status = 1;
        return;
    };
    if st.mode != fs::MODE_DIR {
        return;
    }
    let mut index = 0usize;
    loop {
        let e = match dir_entry_at(ap, index) {
            DirPick::Entry(e) => e,
            DirPick::End => break,
            DirPick::Unopenable => {
                dir_error(out, "tree", path, "cannot open directory");
                *status = 1;
                return;
            }
            DirPick::Unreadable => {
                dir_error(out, "tree", path, "cannot read directory");
                *status = 1;
                return;
            }
        };
        if is_dot_entry(e.name()) {
            index += 1;
            continue;
        }
        let nm = e.name();
        let mut child = [0u8; PATH_MAX];
        let cl = join_path(path, nm.as_bytes(), &mut child);
        let mut cab = [0u8; PATH_MAX];
        let cn = shell.abs_path(&child[..cl], &mut cab);
        let cap = to_str(&cab[..cn]);
        tree_walk(shell, cap, &child[..cl], depth + 1, out, status);
        index += 1;
    }
}

fn cmd_tree(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let target = if cmd.argc > 1 { cmd.argv[1] } else { b"." };
    let mut abs = [0u8; PATH_MAX];
    let n = shell.abs_path(target, &mut abs);
    let ap = to_str(&abs[..n]);
    let mut status = 0;
    tree_walk(shell, ap, target, 0, out, &mut status);
    status
}

fn cmd_alias(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    if cmd.argc <= 1 {
        for a in shell.aliases.iter() {
            if a.nlen == 0 {
                continue;
            }
            putb(out, &a.name[..a.nlen]);
            puts(out, "='");
            putb(out, &a.val[..a.vlen]);
            puts(out, "'\n");
        }
        return 0;
    }
    for k in 1..cmd.argc {
        let a = cmd.argv[k];
        let mut eq = None;
        for (i, &b) in a.iter().enumerate() {
            if b == b'=' {
                eq = Some(i);
                break;
            }
        }
        match eq {
            Some(p) if p > 0 => shell.set_alias(&a[..p], &a[p + 1..]),
            Some(_) => {}
            None => match shell.get_alias(a) {
                Some(val) => {
                    putb(out, a);
                    puts(out, "='");
                    putb(out, val);
                    puts(out, "'\n");
                }
                None => {
                    puts(out, "alias: ");
                    putb(out, a);
                    puts(out, ": not found\n");
                }
            },
        }
    }
    0
}

/// Run a Nuomi (糯米) script. The interpreter lives in [`crate::nuomi`]; this
/// builtin only exists so the language is reachable as `nuomi script.nuomi`.
fn cmd_nuomi(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    crate::nuomi::command(shell, cmd, out)
}

fn put_pad(out: &mut dyn Sink, s: &str, width: usize) {
    puts(out, s);
    let mut n = s.len();
    while n < width {
        putc(out, b' ');
        n += 1;
    }
}

/// One size for `df`, padded to `width`: "7.8M", "512K", "900B". The system
/// volume is 8 MiB, where whole megabytes would show "7M" and hide most of the
/// answer, so M and G carry one decimal.
fn put_space(out: &mut dyn Sink, bytes: u64, width: usize) {
    let mut text = [0u8; 12];
    let mut n = 0usize;
    let (unit, den, dec) = if bytes >= 1u64 << 30 {
        (b'G', 1u64 << 30, true)
    } else if bytes >= 1u64 << 20 {
        (b'M', 1u64 << 20, true)
    } else if bytes >= 1u64 << 10 {
        (b'K', 1u64 << 10, false)
    } else {
        (b'B', 1u64, false)
    };
    let whole = bytes / den;
    let mut digits = [0u8; 20];
    let mut dn = 0usize;
    let mut v = whole;
    loop {
        digits[dn] = b'0' + (v % 10) as u8;
        v /= 10;
        dn += 1;
        if v == 0 {
            break;
        }
    }
    while dn > 0 {
        dn -= 1;
        text[n] = digits[dn];
        n += 1;
    }
    if dec {
        let tenths = (bytes % den) * 10 / den;
        text[n] = b'.';
        n += 1;
        text[n] = b'0' + tenths as u8;
        n += 1;
    }
    text[n] = unit;
    n += 1;
    put_pad(out, core::str::from_utf8(&text[..n]).unwrap_or("?"), width);
}

/// `df`: how much room each volume has left. The kernel had no way to ask for
/// it at all - `df` simply did not exist - so a full (or nearly full) disk was
/// first visible as a failed write, with no command to explain it.
///
/// With no operand the root and every active mount are listed, each answering
/// for its own back end. With operands each path reports the volume it lives
/// on, so `df /disk0` answers about disk0 and a typo says so instead of
/// silently reporting the root disk.
fn cmd_df(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut status = 0i32;
    if cmd.argc > 1 {
        for i in 1..cmd.argc {
            let raw = cmd.argv[i];
            if raw.first() == Some(&b'-') && raw.len() > 1 {
                puts(out, "df: unsupported option: ");
                putb(out, raw);
                puts(out, "\n");
                return 2;
            }
            let mut abs = [0u8; PATH_MAX];
            let n = shell.abs_path(raw, &mut abs);
            if n == 0 {
                puts(out, "df: path too long\n");
                status = 1;
                continue;
            }
            let path = to_str(&abs[..n]);
            match fs::space(path) {
                Some(s) => {
                    put_pad(out, s.fstype(), 10);
                    put_space(out, s.total, 8);
                    put_space(out, s.total.saturating_sub(s.free), 8);
                    put_space(out, s.free, 8);
                    puts(out, path);
                    putc(out, b'\n');
                }
                None => {
                    puts(out, "df: ");
                    puts(out, path);
                    puts(out, ": no space info\n");
                    status = 1;
                }
            }
        }
        return status;
    }

    puts(out, "FSTYPE      SIZE    USED   AVAIL  MOUNTED ON\n");
    let mut rows = 0i32;
    let root = fs::space("/");
    if let Some(s) = root {
        put_pad(out, s.fstype(), 10);
        put_space(out, s.total, 8);
        put_space(out, s.total.saturating_sub(s.free), 8);
        put_space(out, s.free, 8);
        puts(out, "/\n");
        rows += 1;
    }
    let mut table = [fs::MountInfo::zeroed(); fs::MOUNT_MAX];
    let n = fs::mounts(&mut table);
    if n > 0 {
        for i in 0..n as usize {
            let m = &table[i];
            /* "/" is the boot root, already printed above: the mount table can
             * name it too, and listing it twice would read as two disks. */
            if m.active == 0 || m.path() == "/" {
                continue;
            }
            match fs::space(m.path()) {
                Some(s) => {
                    put_pad(out, s.fstype(), 10);
                    put_space(out, s.total, 8);
                    put_space(out, s.total.saturating_sub(s.free), 8);
                    put_space(out, s.free, 8);
                    puts(out, m.path());
                    putc(out, b'\n');
                    rows += 1;
                }
                None => {
                    /* A read-only or counter-less volume still belongs in the
                     * list; saying so is better than leaving the reader to
                     * wonder why a mounted disk is missing. */
                    put_pad(out, m.fstype(), 10);
                    put_pad(out, "-", 8);
                    put_pad(out, "-", 8);
                    put_pad(out, "-", 8);
                    puts(out, m.path());
                    puts(out, "  (no space info)\n");
                    rows += 1;
                }
            }
        }
    }
    if rows == 0 {
        puts(out, "df: no volume to report\n");
        return 1;
    }
    status
}

fn find_sub(hay: &[u8], needle: &[u8]) -> Option<usize> {
    if needle.len() > hay.len() {
        return None;
    }
    for i in 0..=(hay.len() - needle.len()) {
        if &hay[i..i + needle.len()] == needle {
            return Some(i);
        }
    }
    None
}

/// Read the value of a fixed key on one flat mounts.json line.
fn json_field<'a>(line: &'a [u8], key: &[u8]) -> Option<&'a [u8]> {
    let mut pat = [0u8; 24];
    let mut n = 0;
    pat[n] = b'"'; n += 1;
    for &b in key.iter() {
        if n + 4 >= pat.len() { return None; }
        pat[n] = b; n += 1;
    }
    pat[n] = b'"'; n += 1;
    pat[n] = b':'; n += 1;
    pat[n] = b'"'; n += 1;
    let at = find_sub(line, &pat[..n])? + n;
    let mut end = at;
    while end < line.len() && line[end] != b'"' {
        end += 1;
    }
    if end == at { None } else { Some(&line[at..end]) }
}

fn list_mounts(out: &mut dyn Sink) -> i32 {
    let mut table = [fs::MountInfo::zeroed(); fs::MOUNT_MAX];
    let n = fs::mounts(&mut table);
    if n < 0 {
        puts(out, "mounts: kernel rejected the request\n");
        return 1;
    }
    puts(out, "MOUNT POINT          DEVICE       FSTYPE      MODE\n");
    if n == 0 {
        puts(out, "(no mounts)\n");
    }
    for i in 0..n as usize {
        let m = &table[i];
        if m.active == 0 {
            continue;
        }
        put_pad(out, m.path(), 21);
        put_pad(out, m.dev(), 13);
        put_pad(out, m.fstype(), 12);
        puts(out, if m.readonly != 0 { "ro\n" } else { "rw\n" });
    }
    0
}

fn cmd_drives(_shell: &mut Shell, _cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    list_mounts(out)
}

/// Is `path` already a live mount point? `mount -a` replays the configured
/// table, but boot has already mounted everything in it and the kernel refuses
/// a second mount on a path that is in use (vfs_mount_add returns -1). A blind
/// replay therefore reported every configured volume as "not mounted" on a
/// system that was in fact fully mounted.
fn is_mounted(path: &[u8]) -> bool {
    let mut table = [fs::MountInfo::zeroed(); fs::MOUNT_MAX];
    let n = fs::mounts(&mut table);
    if n <= 0 {
        return false;
    }
    for i in 0..n as usize {
        let m = &table[i];
        if m.active != 0 && m.path().as_bytes() == path {
            return true;
        }
    }
    false
}

/// mount [-a] | mount <dev> <path> [fstype]
fn cmd_mount(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    if cmd.argc == 1 {
        return list_mounts(out);
    }
    if cmd.argv[1] == b"-a" {
        let fd = match fs::open("/.novusfs/mounts.json", false) {
            Some(value) => value,
            None => { puts(out, "mount: cannot open /.novusfs/mounts.json\n"); return 1; }
        };
        let mut text = [0u8; 4096];
        let n = fs::read(fd, &mut text);
        fs::close(fd);
        if n <= 0 {
            puts(out, "mount: cannot read the mount table\n");
            return 1;
        }
        let mut failed = 0i32;
        let mut start = 0usize;
        let len = n as usize;
        while start < len {
            let mut end = start;
            while end < len && text[end] != b'\n' { end += 1; }
            let line = &text[start..end];
            start = if end < len { end + 1 } else { end };
            let path = json_field(line, b"path");
            let dev = json_field(line, b"dev");
            let fstype = json_field(line, b"fstype");
            if let (Some(p), Some(d), Some(f)) = (path, dev, fstype) {
                if p.len() != 1 || p[0] != b'/' {
                    /* Already mounted where the table wants it: that is the
                     * state this command is trying to reach, so skip it. */
                    if is_mounted(p) {
                        continue;
                    }
                    if !fs::mount(to_str(p), to_str(d), to_str(f)) {
                        failed += 1;
                        puts(out, "mount: ");
                        puts(out, to_str(p));
                        puts(out, " (");
                        puts(out, to_str(d));
                        puts(out, ") not mounted\n");
                    }
                }
            }
        }
        if failed > 0 {
            puts(out, "mount: ");
            put_dec(out, failed as u64);
            puts(out, " volume(s) not mounted\n");
        }
        return list_mounts(out);
    }
    if cmd.argc < 3 {
        puts(out, "usage: mount [-a] | mount <dev> <path> [fstype]\n");
        return 2;
    }
    let mut abs = [0u8; PATH_MAX];
    let n = shell.abs_path(cmd.argv[2], &mut abs);
    if n == 0 {
        puts(out, "mount: path too long\n");
        return 1;
    }
    let fstype = if cmd.argc > 3 { to_str(cmd.argv[3]) } else { "auto" };
    if fs::mount(to_str(&abs[..n]), to_str(cmd.argv[1]), fstype) {
        0
    } else {
        puts(out, "mount: failed (unknown device, volume or mount point)\n");
        1
    }
}

fn cmd_umount(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    if cmd.argc < 2 {
        puts(out, "usage: umount <path>\n");
        return 2;
    }
    let mut abs = [0u8; PATH_MAX];
    let n = shell.abs_path(cmd.argv[1], &mut abs);
    if n == 0 {
        puts(out, "umount: path too long\n");
        return 1;
    }
    let rc = fs::umount_result(to_str(&abs[..n]));
    if rc == 0 { return 0; }
    puts(out, if rc == crate::sys::SVC_EBUSY { "umount: volume is busy\n" }
              else if rc == crate::sys::SVC_EIO { "umount: could not sync volume\n" }
              else { "umount: not mounted or invalid path\n" });
    1
}

/* ---- novusd: file-backed command channel -------------------------------- */

fn novusd_read(path: &str, buf: &mut [u8]) -> Option<usize> {
    let fd = fs::open(path, false)?;
    let n = fs::read(fd, buf);
    fs::close(fd);
    if n < 0 { None } else { Some(n as usize) }
}

fn cmd_novusd(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    use crate::novusd_proto as np;

    let req_path = core::str::from_utf8(np::REQ_PATH).unwrap_or("");
    let rsp_path = core::str::from_utf8(np::RSP_PATH).unwrap_or("");

    // The daemon has no cwd of its own, so resolve path-like arguments here.
    let wants_path = matches!(cmd.argv.get(0).copied().unwrap_or(&[]),
        b"scan" | b"update" | b"schedule");
    let mut abs = [0u8; PATH_MAX];
    let mut args = [0u8; 240];
    let mut n = 0usize;
    for i in 1..cmd.argc {
        let mut a = cmd.argv[i];
        if a.is_empty() || n >= args.len() {
            continue;
        }
        if i == 1 && wants_path {
            let len = shell.abs_path(a, &mut abs);
            if len > 0 {
                a = &abs[..len];
            }
        }
        if n > 0 {
            args[n] = b' ';
            n += 1;
        }
        let take = a.len().min(args.len() - n);
        args[n..n + take].copy_from_slice(&a[..take]);
        n += take;
    }

    let mut rbuf = [0u8; 4096];
    let seq = novusd_read(rsp_path, &mut rbuf)
        .and_then(|len| np::response_from(&rbuf[..len]).ok())
        .map(|rsp| rsp.seq.wrapping_add(1))
        .unwrap_or(1);

    let req = np::make_request(seq, 0, &args[..n]);
    let _ = fs::mkdir("/temp");
    let _ = fs::mkdir("/temp/novusd");
    let Ok(fd) = fs::openat(fs::AT_FDCWD, req_path, fs::O_WRONLY | fs::O_CREAT) else {
        puts(out, "novusd: cannot open request file\n");
        return 1;
    };
    let _ = fs::write(fd, crate::ipc::bytes_of(&req));
    fs::close(fd);

    // Console-mode nsh constructs Shell with no cached port; look sysinfo up
    // here so the daemon can still be started from a serial session.
    let sys_port = if shell.sys_port != 0 {
        shell.sys_port
    } else {
        crate::ipc::lookup(sinfo::PORT_NAME).unwrap_or(0)
    };

    // APPS_ERUNNING (-100) means the resident daemon is already serving.
    if sys_port != 0 {
        match sinfo::spawn_name(sys_port, "novusd") {
            Some(rc) if rc >= 0 || rc == -100 => {}
            Some(rc) => {
                puts(out, "novusd: spawn refused (");
                put_dec(out, rc.unsigned_abs() as u64);
                puts(out, ")\n");
                return 1;
            }
            None => {
                puts(out, "novusd: sysinfo unavailable\n");
                return 1;
            }
        }
    }

    let start = if sys_port != 0 {
        sinfo::stats(sys_port).map(|s| s.uptime).unwrap_or(0)
    } else {
        0
    };
    let mut spins = 0u32;
    loop {
        if let Some(len) = novusd_read(rsp_path, &mut rbuf) {
            if let Ok(rsp) = np::response_from(&rbuf[..len]) {
                if rsp.magic == *np::RSP_MAGIC && rsp.seq == seq {
                    let take = (rsp.len as usize).min(rsp.out.len());
                    putb(out, &rsp.out[..take]);
                    return if rsp.code == 0 { 0 } else { 1 };
                }
            }
        }
        spins = spins.wrapping_add(1);
        if spins & 0x3F == 0 && sys_port != 0 {
            let now = sinfo::stats(sys_port).map(|s| s.uptime).unwrap_or(start);
            if now.wrapping_sub(start) > 1200 {
                puts(out, "novusd: daemon did not answer\n");
                return 1;
            }
        }
        /* B-39: park a tick between polls. While this spun, the 1200-tick
         * deadline below could never be reached (uptime barely moved per
         * poll), so a hung novusd meant an infinite busy loop instead of a
         * "did not answer" after 12 s. */
        crate::sys::sleep_ticks(1);
    }
}

/* ---- dispatch ---------------------------------------------------------- */

/// Longest line an alias expansion can produce: an interactive line
/// (nsh::LINE_MAX, 320) with the alias name swapped for its value (at most 48
/// bytes longer), plus room for the arguments re-quoted.
const ALIAS_LINE_MAX: usize = 512;

fn alias_put(line: &mut [u8], n: &mut usize, b: u8) -> bool {
    if *n >= line.len() {
        return false;
    }
    line[*n] = b;
    *n += 1;
    true
}

/// Append one argument, quoted so the second parse sees exactly the bytes the
/// first parse produced. Arguments have already been unquoted and glob-expanded
/// once; pasting them back bare would expand `$`/`*` a second time.
fn alias_put_arg(line: &mut [u8], n: &mut usize, arg: &[u8]) -> bool {
    if !arg.iter().any(|&b| b == b'\'') {
        if !alias_put(line, n, b'\'') {
            return false;
        }
        for &b in arg {
            if !alias_put(line, n, b) {
                return false;
            }
        }
        return alias_put(line, n, b'\'');
    }
    /* A single quote cannot live inside single quotes; use double quotes and
     * escape the three bytes the parser still treats specially there. */
    if !alias_put(line, n, b'"') {
        return false;
    }
    for &b in arg {
        if b == b'"' || b == b'\\' || b == b'$' {
            if !alias_put(line, n, b'\\') {
                return false;
            }
        }
        if !alias_put(line, n, b) {
            return false;
        }
    }
    alias_put(line, n, b'"')
}

/// Run `alias_val` with the caller's arguments appended. Reports an expansion
/// that cannot fit instead of dropping the tail of the command line.
fn run_alias_value(
    shell: &mut Shell,
    alias_val: &[u8],
    cmd: &Cmd,
    stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    let mut line = [0u8; ALIAS_LINE_MAX];
    let mut n = 0usize;
    let mut fits = true;
    for &b in alias_val {
        if !alias_put(&mut line, &mut n, b) {
            fits = false;
            break;
        }
    }
    for k in 1..cmd.argc {
        if !fits {
            break;
        }
        fits = alias_put(&mut line, &mut n, b' ') && alias_put_arg(&mut line, &mut n, cmd.argv[k]);
    }
    if !fits {
        puts(out, "alias: ");
        putb(out, cmd.argv[0]);
        puts(out, ": expansion too long\n");
        return 1;
    }
    shell.run_line_inherit(&line[..n], out, stdin)
}

/// Resolve and run a command. Returns the exit status (127 = not found).
pub fn run(shell: &mut Shell, cmd: &Cmd, stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    if cmd.argc == 0 {
        return 0;
    }
    let name = cmd.argv[0];

    // User-defined aliases. The value replaces the name and the caller's
    // arguments are appended, so `alias l='ls -l'` followed by `l /tmp` still
    // lists /tmp. The old code ran the bare value and dropped every argument -
    // and because the value usually starts with the aliased word itself
    // (`alias ls='ls -l'`), it also re-expanded without end.
    let mut aval = [0u8; 64];
    let mut avlen = 0usize;
    if let Some(v) = shell.get_alias(name) {
        avlen = v.len();
        aval[..avlen].copy_from_slice(v);
    }
    if avlen > 0 && !shell.alias_in_flight(name) {
        if !shell.alias_enter(name) {
            puts(out, "alias: ");
            putb(out, name);
            puts(out, ": expansion nested too deep\n");
            return 1;
        }
        let rc = run_alias_value(shell, &aval[..avlen], cmd, stdin, out);
        shell.alias_leave();
        return rc;
    }

    if let Some(f) = lookup_builtin(name) {
        return f(shell, cmd, stdin, out);
    }

    // Optional cmd.exe compatibility aliases (default off).
    if shell.cmd_aliases {
        let real: &str = match to_str(name) {
            "dir" => "ls",
            "copy" => "cp",
            "del" => "rm",
            "move" => "mv",
            "type" => "cat",
            "cls" => "clear",
            _ => "",
        };
        if !real.is_empty() {
            if let Some(f) = lookup_builtin(real.as_bytes()) {
                return f(shell, cmd, stdin, out);
            }
        }
    }

    // External: a registered built-in application launched by name.
    if shell.sys_port != 0 {
        if let Some(rc) = sinfo::spawn_name(shell.sys_port, to_str(name)) {
            if rc >= 0 {
                return 0;
            }
        }
    }
    puts(out, to_str(name));
    puts(out, ": command not found\n");
    127
}

/* Report the 3D engine and optionally rasterise a small triangle into a
 * vidmem object. The object is never presented, so this cannot disturb the
 * desktop; it exercises the whole syscall path end to end. */
fn cmd_gfx3d(_shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut q = sys::Gfx3dQuery {
        available: 0, intel_ready: 0, intel_gen: 0, max_vertices: 0,
        max_pixels: 0, backend: 0, triangles: 0, reserved: 0,
    };
    if sys::gfx3d_query(&mut q) < 0 {
        puts(out, "gfx3d: syscall unavailable (kernel built without DWM)\n");
        return 1;
    }
    puts(out, "gfx3d: engine=");
    put_dec(out, q.available as u64);
    puts(out, " intel=");
    put_dec(out, q.intel_ready as u64);
    puts(out, " gen=");
    put_dec(out, q.intel_gen as u64);
    puts(out, " last_triangles=");
    put_dec(out, q.triangles as u64);
    puts(out, "\n");
    if cmd.argc < 2 || to_str(cmd.argv[1]) != "demo" {
        puts(out, "usage: gfx3d demo\n");
        return 0;
    }
    let one = 1i32 << 16;
    let handle = sys::vmem_alloc(32 * 32 * 4, 0);
    if handle == 0 {
        puts(out, "gfx3d: vidmem allocation failed\n");
        return 1;
    }
    let v = [
        sys::Gfx3dVertex { x: -12 * one, y: -10 * one, z: 0, color: 0xFFFF0000 },
        sys::Gfx3dVertex { x:  12 * one, y: -10 * one, z: 0, color: 0xFFFF0000 },
        sys::Gfx3dVertex { x:  0,        y:  12 * one, z: 0, color: 0xFFFF0000 },
    ];
    let mut g = sys::Gfx3dCmd {
        target: handle, flags: sys::GFX3D_F_CLEAR | sys::GFX3D_F_DEPTH,
        x: 0, y: 0, w: 32, h: 32, vertices_va: v.as_ptr() as u32, count: 3,
        matrix: [0; 16], light: [0; 3], clear: 0xFF000000, pad: 0,
    };
    g.matrix[0] = one;
    g.matrix[5] = one;
    g.matrix[10] = one;
    g.matrix[15] = one;
    let rc = sys::gfx3d_draw(&g);
    puts(out, "gfx3d demo: triangles=");
    put_dec(out, if rc < 0 { 0 } else { rc as u64 });
    puts(out, "\n");
    sys::vmem_free(handle);
    if rc < 0 { 1 } else { 0 }
}

fn cmd_version(_shell: &mut Shell, _cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    puts(out, "Novus OS ");
    puts(out, env!("NOVUS_VERSION"));
    puts(out, " (");
    puts(out, env!("NOVUS_VERSION_NAME"));
    puts(out, ")\n");
    0
}

const BUILTINS: &[(&str, Bfn)] = &[
    ("version", cmd_version),
    ("--version", cmd_version),
    ("-V", cmd_version),
    ("ls", cmd_ls),
    ("cd", cmd_cd),
    ("pwd", cmd_pwd),
    ("cat", cmd_cat),
    ("echo", cmd_echo),
    ("mkdir", cmd_mkdir),
    ("rmdir", cmd_rmdir),
    ("rm", cmd_rm),
    ("cp", cmd_cp),
    ("mv", cmd_mv),
    ("ln", cmd_ln),
    ("stat", cmd_stat),
    ("env", cmd_env),
    ("export", cmd_export),
    ("unset", cmd_unset),
    ("clear", cmd_clear),
    ("help", cmd_help),
    ("dmesg", cmd_dmesg),
    ("seektest", cmd_seektest),
    ("iotest", cmd_iotest),
    ("hwinfo", cmd_hwinfo),
    ("memtest", cmd_memtest),
    ("forktest", cmd_forktest),
    ("tz", cmd_tz),
    ("date", cmd_date),
    ("ps", cmd_ps),
    ("grep", cmd_grep),
    ("find", cmd_find),
    ("history", cmd_history),
    ("true", cmd_true),
    ("false", cmd_false),
    ("whoami", cmd_whoami),
    ("which", cmd_which),
    ("touch", cmd_touch),
    ("wc", cmd_wc),
    ("head", cmd_head),
    ("tail", cmd_tail),
    ("tree", cmd_tree),
    ("alias", cmd_alias),
    ("drives", cmd_drives),
    ("df", cmd_df),
    ("mount", cmd_mount),
    ("umount", cmd_umount),
    ("nuomi", cmd_nuomi),
    ("gfx3d", cmd_gfx3d),
    ("update", cmd_update),
    ("novusd", cmd_novusd),
    ("run", cmd_run),
    ("install", cmd_install),
    /* BusyBox-style applets (apps/src/shell/applets.rs). */
    ("seq", super::applets::cmd_seq),
    ("sort", super::applets::cmd_sort),
    ("uniq", super::applets::cmd_uniq),
    ("cut", super::applets::cmd_cut),
    ("tr", super::applets::cmd_tr),
    ("tee", super::applets::cmd_tee),
    ("rev", super::applets::cmd_rev),
    ("nl", super::applets::cmd_nl),
    ("printf", super::applets::cmd_printf),
    ("base64", super::applets::cmd_base64),
    ("hexdump", super::applets::cmd_hexdump),
    ("sha256sum", super::applets::cmd_sha256sum),
    ("cmp", super::applets::cmd_cmp),
    ("basename", super::applets::cmd_basename),
    ("dirname", super::applets::cmd_dirname),
    ("du", super::applets::cmd_du),
    ("uname", super::applets::cmd_uname),
    ("hostname", super::applets::cmd_hostname),
    ("id", super::applets::cmd_id),
    ("uptime", super::applets::cmd_uptime),
    ("free", super::applets::cmd_free),
    ("sleep", super::applets::cmd_sleep),
    ("kill", super::applets::cmd_kill),
    ("reboot", super::applets::cmd_reboot),
    ("poweroff", super::applets::cmd_poweroff),
    ("yes", super::applets::cmd_yes),
    ("test", super::applets::cmd_test),
    ("[", super::applets::cmd_test),
];
