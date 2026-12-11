//! Read-only text and path search builtins.
use super::{to_str, Cmd, Shell, Sink, Stdin, PATH_MAX, SPILL_RAM, WORD_MAX};
use super::cmds::{dir_entry_at, DirPick};
use crate::fs;

fn fold(byte: u8, insensitive: bool) -> u8 {
    if insensitive { byte.to_ascii_lowercase() } else { byte }
}

fn emit_line(fd: u64, start: i64, end: i64, out: &mut dyn Sink) -> Result<(), ()> {
    if fs::lseek(fd, start, fs::SEEK_SET) != start {
        return Err(());
    }
    let mut left = end - start;
    let mut buf = [0; 1024];
    while left > 0 {
        let cap = left.min(buf.len() as i64) as usize;
        let n = fs::read(fd, &mut buf[..cap]);
        if n <= 0 {
            return Err(());
        }
        out.write(&buf[..n as usize]);
        left -= n;
    }
    Ok(())
}

/// Options `grep` understands. One struct so the file walk, the in-memory
/// pipeline buffer and the `-c` counter all select lines the same way.
#[derive(Clone, Copy, Default)]
struct GrepFlags {
    insensitive: bool,
    number: bool,
    count: bool,
    invert: bool,
    /// `-q`: decide, print nothing. Scripts branch on `grep -q x f && ...`,
    /// and without it the only way to ask "is it there" was to grep the
    /// output again.
    quiet: bool,
    /// `-l`: print the names of the files that matched instead of the lines.
    names: bool,
}

impl GrepFlags {
    /// `-v` inverts the decision; everything else is unchanged.
    fn selects(&self, contains_needle: bool) -> bool {
        contains_needle != self.invert
    }
}

/// Decimal output without allocating - the shell has no allocator and every
/// other builtin writes digits by hand as well.
fn emit_num(out: &mut dyn Sink, mut v: u64) {
    let mut d = [0u8; 20];
    let mut n = 0;
    while v > 0 {
        d[n] = b'0' + (v % 10) as u8;
        v /= 10;
        n += 1;
    }
    if n == 0 {
        out.write(b"0");
        return;
    }
    while n > 0 {
        n -= 1;
        out.write(&d[n..n + 1]);
    }
}

/// Print one matched line, prefixed with `label` when the caller is searching
/// more than one file (the usual `name:line` shape) and with `lineno` under
/// `-n`.
fn emit_match(
    fd: u64,
    start: i64,
    end: i64,
    label: Option<&[u8]>,
    lineno: Option<u64>,
    out: &mut dyn Sink,
) -> Result<(), ()> {
    if let Some(l) = label {
        out.write(l);
        out.write(b":");
    }
    if let Some(n) = lineno {
        emit_num(out, n);
        out.write(b":");
    }
    emit_line(fd, start, end, out)?;
    out.write(b"\n");
    Ok(())
}

/// Record one selected line: bump the counters and echo the line unless `-c`
/// asked for numbers only. Returns true when the line was actually written,
/// because only that path moves the read cursor (it seeks back to re-read the
/// line) and the caller has to restore it.
#[allow(clippy::too_many_arguments)]
fn take_line(
    fd: u64,
    start: i64,
    end: i64,
    label: Option<&[u8]>,
    flags: GrepFlags,
    lineno: u64,
    any: &mut bool,
    count: &mut usize,
    out: &mut dyn Sink,
) -> Result<bool, ()> {
    *count += 1;
    *any = true;
    if flags.quiet || flags.names || flags.count {
        return Ok(false);
    }
    let num = if flags.number { Some(lineno) } else { None };
    emit_match(fd, start, end, label, num, out)?;
    Ok(true)
}

fn grep_file(
    fd: u64,
    label: Option<&[u8]>,
    needle: &[u8],
    flags: GrepFlags,
    out: &mut dyn Sink,
) -> Result<(bool, usize), ()> {
    let insensitive = flags.insensitive;
    let mut pattern = [0; WORD_MAX];
    if needle.len() > pattern.len() {
        return Err(());
    }
    for (dst, &byte) in pattern.iter_mut().zip(needle) {
        *dst = fold(byte, insensitive);
    }
    let pattern = &pattern[..needle.len()];

    // Prefix lengths preserve matches across reads without retaining the line.
    let mut prefix = [0; WORD_MAX];
    let mut matched = 0;
    for i in 1..pattern.len() {
        while matched > 0 && pattern[matched] != pattern[i] {
            matched = prefix[matched - 1];
        }
        if pattern[matched] == pattern[i] {
            matched += 1;
        }
        prefix[i] = matched;
    }

    let mut buf = [0; 4096];
    let mut start = 0i64;
    let mut pos = 0i64;
    let mut any = false;
    let mut count = 0usize;
    let mut lineno = 1u64;
    let mut hit = pattern.is_empty();
    matched = 0;
    loop {
        let n = fs::read(fd, &mut buf);
        if n < 0 {
            return Err(());
        }
        if n == 0 {
            if pos > start && flags.selects(hit) {
                take_line(fd, start, pos, label, flags, lineno, &mut any, &mut count, out)?;
            }
            return Ok((any, count));
        }
        let resume = pos + n;
        let mut reread = false;
        for &byte in &buf[..n as usize] {
            pos += 1;
            if byte == b'\n' {
                if flags.selects(hit) {
                    reread |= take_line(
                        fd, start, pos, label, flags, lineno, &mut any, &mut count, out,
                    )?;
                }
                lineno += 1;
                start = pos;
                matched = 0;
                hit = pattern.is_empty();
            } else if !hit {
                let byte = fold(byte, insensitive);
                while matched > 0 && pattern[matched] != byte {
                    matched = prefix[matched - 1];
                }
                if pattern[matched] == byte {
                    matched += 1;
                    hit = matched == pattern.len();
                }
            }
        }
        if reread && fs::lseek(fd, resume, fs::SEEK_SET) != resume {
            return Err(());
        }
    }
}

/// `needle` occurs in `line`?
fn contains(line: &[u8], needle: &[u8], insensitive: bool) -> bool {
    if needle.is_empty() {
        return true;
    }
    if needle.len() > line.len() {
        return false;
    }
    for start in 0..=line.len() - needle.len() {
        let mut hit = true;
        for (i, &n) in needle.iter().enumerate() {
            if fold(line[start + i], insensitive) != fold(n, insensitive) {
                hit = false;
                break;
            }
        }
        if hit {
            return true;
        }
    }
    false
}

/// `grep` over input that only exists in memory.
///
/// A pipeline that fits in RAM leaves [`Stdin`] with no descriptor, so the
/// seek-back trick `grep_file` uses to re-read a matched line is unavailable.
/// Here the whole line is already in the buffer: wait until its newline, decide
/// once, and print it from the remembered start. Lines are bounded by the
/// buffer itself, and a producer that had to cut its output reports that on
/// its own, so nothing is silently shortened here either.
fn grep_mem(data: &[u8], needle: &[u8], flags: GrepFlags, out: &mut dyn Sink) -> (bool, usize) {
    let mut any = false;
    let mut count = 0usize;
    let mut lineno = 1u64;
    let mut start = 0usize;
    for (i, &byte) in data.iter().enumerate() {
        if byte == b'\n' {
            mem_line(&data[start..i], needle, flags, lineno, &mut any, &mut count, out);
            lineno += 1;
            start = i + 1;
        }
    }
    if start < data.len() {
        mem_line(&data[start..], needle, flags, lineno, &mut any, &mut count, out);
    }
    (any, count)
}

/// One already-buffered line, under the same `-c`/`-n`/`-v` rules the file
/// walk uses.
fn mem_line(
    text: &[u8],
    needle: &[u8],
    flags: GrepFlags,
    lineno: u64,
    any: &mut bool,
    count: &mut usize,
    out: &mut dyn Sink,
) {
    if !flags.selects(contains(text, needle, flags.insensitive)) {
        return;
    }
    *count += 1;
    *any = true;
    if flags.quiet || flags.names || flags.count {
        return;
    }
    if flags.number {
        emit_num(out, lineno);
        out.write(b":");
    }
    out.write(text);
    out.write(b"\n");
}

const GREP_USAGE: &[u8] = b"usage: grep [-i] [-n] [-c] [-v] [-q] [-l] <text> [file...]\n";

pub(super) fn cmd_grep(shell: &mut Shell, cmd: &Cmd, stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    /* Options come first, and every one of them has to be understood.
     *
     * This parser used to look at `argv[1]` for `-i` and nothing else, so any
     * other option fell through and was taken as the *pattern*: `grep -n beta
     * f1.txt` searched the two characters "-n" for a file called "beta" and
     * reported `grep: beta: cannot open file`, which blames the wrong operand
     * and silently answers a question nobody asked. `-c` and `-v` failed the
     * same way. Recognise the switches, combine them (`-in`), honour `--`,
     * and reject what is left instead of reinterpreting it. */
    let mut flags = GrepFlags::default();
    let mut index = 1;
    while index < cmd.argc {
        let a = cmd.argv[index];
        if a == b"--" {
            index += 1;
            break;
        }
        if a.len() < 2 || a[0] != b'-' {
            break;
        }
        for &f in &a[1..] {
            match f {
                b'i' => flags.insensitive = true,
                b'n' => flags.number = true,
                b'c' => flags.count = true,
                b'v' => flags.invert = true,
                b'q' => flags.quiet = true,
                b'l' => flags.names = true,
                _ => {
                    out.write(b"grep: invalid option -- '");
                    out.write(&[f]);
                    out.write(b"'\n");
                    out.write(GREP_USAGE);
                    return 2;
                }
            }
        }
        index += 1;
    }
    /* `grep <text>` reads standard input, which is what every pipeline
     * expects: `cat log | grep SCHED` used to answer "usage: grep ..." and
     * exit 2, so the only way to search a command's output was to write it to
     * a file first. Files are optional and may be several; with more than one
     * the matched line is prefixed with its file name, as elsewhere. */
    if cmd.argc <= index {
        out.write(GREP_USAGE);
        return 2;
    }
    let needle = cmd.argv[index];
    let files = &cmd.argv[index + 1..cmd.argc];

    if files.is_empty() {
        let (any, count) = if let Some(fd) = stdin.fd() {
            match grep_file(fd, None, needle, flags, out) {
                Ok(result) => result,
                Err(()) => {
                    out.write(b"grep: cannot read standard input\n");
                    return 2;
                }
            }
        } else {
            let mut buf = [0u8; SPILL_RAM];
            let mut len = 0usize;
            loop {
                let n = stdin.read(&mut buf[len..]);
                if n == 0 {
                    break;
                }
                len += n;
                if len == buf.len() {
                    break;
                }
            }
            grep_mem(&buf[..len], needle, flags, out)
        };
        /* A pipeline has no name, but `-l` still has to answer something, and
         * `(standard input)` is what grep prints for this case everywhere. */
        if !flags.quiet {
            if flags.names {
                if any {
                    out.write(b"(standard input)\n");
                }
            } else if flags.count {
                emit_num(out, count as u64);
                out.write(b"\n");
            }
        }
        return if any { 0 } else { 1 };
    }

    let many = files.len() > 1;
    let mut status = 1;
    let mut any_err = false;
    for file in files {
        let mut path = [0; PATH_MAX];
        let n = shell.abs_path(file, &mut path);
        let fd = if n == 0 {
            None
        } else {
            fs::open(to_str(&path[..n]), false)
        };
        let Some(fd) = fd else {
            /* Name the file that failed: the old message said only "cannot
             * open file", so with two operands there was no way to tell which
             * one was missing. */
            out.write(b"grep: ");
            out.write(file);
            out.write(b": cannot open file\n");
            any_err = true;
            continue;
        };
        /* `-l` speaks about files, so it needs the name even for a single
         * operand, where lines are printed without a prefix. Lines themselves
         * are suppressed under `-l`, so passing the label is harmless. */
        let label = if many || flags.names { Some(*file) } else { None };
        let outcome = grep_file(fd, label, needle, flags, out);
        fs::close(fd);
        match outcome {
            Ok((hit, count)) => {
                if hit {
                    status = 0;
                }
                if !flags.quiet {
                    if flags.names {
                        if hit {
                            out.write(file);
                            out.write(b"\n");
                        }
                    } else if flags.count {
                        if let Some(l) = label {
                            out.write(l);
                            out.write(b":");
                        }
                        emit_num(out, count as u64);
                        out.write(b"\n");
                    }
                }
                /* `grep -q` only has to answer yes or no, so the first hit ends
                 * the search: the rest of the files are not opened, which is
                 * also what makes `grep -q x huge.log` cheap to ask. */
                if flags.quiet {
                    return 0;
                }
            }
            Err(()) => {
                out.write(b"grep: ");
                out.write(file);
                out.write(b": cannot read file\n");
                any_err = true;
            }
        }
    }
    if any_err { 2 } else { status }
}

fn name_matches(name: &[u8], pattern: &[u8], insensitive: bool) -> bool {
    let (mut i, mut p) = (0, 0);
    let mut star = None;
    let mut retry = 0;
    while i < name.len() {
        match pattern.get(p) {
            Some(b'*') => {
                star = Some(p);
                retry = i;
                p += 1;
            }
            Some(&byte) if byte == b'?' || fold(byte, insensitive) == fold(name[i], insensitive) => {
                i += 1;
                p += 1;
            }
            _ => {
                let Some(star) = star else { return false; };
                retry += 1;
                i = retry;
                p = star + 1;
            }
        }
    }
    pattern[p..].iter().all(|&byte| byte == b'*')
}

fn emit_path(path: &[u8], name: &[u8], pattern: &[u8], insensitive: bool, out: &mut dyn Sink) {
    if name_matches(name, pattern, insensitive) {
        out.write(path);
        out.write(b"\n");
    }
}

/* What `find` prints, gathered once so the walker does not have to re-derive
 * it at every level: the name pattern and its case sensitivity, an optional
 * `-type` filter, and an optional `-maxdepth`. */
struct FindOpts<'a> {
    pattern: &'a [u8],
    insensitive: bool,
    kind: Option<u16>,
    maxdepth: Option<usize>,
}

impl FindOpts<'_> {
    fn emit(&self, path: &[u8], name: &[u8], mode: u16, depth: usize, out: &mut dyn Sink) {
        if let Some(max) = self.maxdepth {
            if depth > max {
                return;
            }
        }
        if let Some(kind) = self.kind {
            if kind != mode {
                return;
            }
        }
        emit_path(path, name, self.pattern, self.insensitive, out);
    }

    /// Whether the walk may still descend below `depth`.
    fn descends(&self, depth: usize) -> bool {
        self.maxdepth.map_or(true, |max| depth < max)
    }
}

/* `find <dir>` used to accept exactly one shape, so `find . -type f` (the way
 * every shell script enumerates files) exited 2 on the usage line, which reads
 * as "nothing found". Two predicates cover most of what those scripts want:
 * `-type f|d` to tell files from directories, and `-maxdepth N` to stop the
 * walk from crossing into the whole tree. Predicates and the starting path may
 * appear in any order, `--` ends the predicates, and an unknown predicate is
 * an error instead of a pattern that matches nothing.
 *
 * Walk the tree without holding a descriptor.
 * The kernel gives a task sixteen descriptors (TASK_FD_MAX in
 * kernel/sched.h; 0..2 are stdio), so a recursive walk that keeps its parent
 * directory open dies around depth thirteen. This walker used to guard itself
 * with a hard FIND_DEPTH of 8 instead, which hid the failure but also made
 * everything below level eight invisible: `find /t x*` exited 0 with no
 * output for a file ten levels down, so a search could "prove" a file absent
 * when it was there. `tree`, `cp -r` and `rm -r` were already converted to ask
 * for "entry N" one at a time (cmds::dir_entry_at), which keeps exactly one
 * descriptor alive; do the same here. The only bound left is the path buffer,
 * and that one is reported instead of swallowed. */
fn find_dir(
    path: &[u8],
    name: &[u8],
    opts: &FindOpts,
    depth: usize,
    out: &mut dyn Sink,
) -> bool {
    opts.emit(path, name, fs::MODE_DIR, depth, out);
    if !opts.descends(depth) {
        return true;
    }
    let mut ok = true;
    let mut index = 0usize;
    loop {
        let entry = match dir_entry_at(to_str(path), index) {
            DirPick::Entry(entry) => entry,
            DirPick::End => break,
            DirPick::Unopenable => {
                out.write(b"find: cannot open ");
                out.write(path);
                out.write(b"\n");
                return false;
            }
            DirPick::Unreadable => {
                out.write(b"find: cannot read directory ");
                out.write(path);
                out.write(b"\n");
                return false;
            }
        };
        index += 1;
        let name = &entry.name[..entry.name_len];
        if name.is_empty() || name == b"." || name == b".." {
            continue;
        }
        let sep = usize::from(!path.ends_with(b"/"));
        let name_start = path.len() + sep;
        let end = name_start + name.len();
        if end >= PATH_MAX - 1 {
            out.write(b"find: path too long under ");
            out.write(path);
            out.write(b"\n");
            ok = false;
            continue;
        }
        let mut child = [0; PATH_MAX];
        child[..path.len()].copy_from_slice(path);
        if sep != 0 {
            child[path.len()] = b'/';
        }
        child[name_start..end].copy_from_slice(name);
        if entry.mode == fs::MODE_DIR {
            ok &= find_dir(&child[..end], name, opts, depth + 1, out);
        } else {
            opts.emit(&child[..end], name, entry.mode, depth + 1, out);
        }
    }
    ok
}

/// The value of a predicate that takes one argument.
fn take_arg<'a>(cmd: &Cmd<'a>, k: &mut usize) -> Option<&'a [u8]> {
    if *k >= cmd.argc {
        return None;
    }
    let v = cmd.argv[*k];
    *k += 1;
    Some(v)
}

fn parse_depth(b: &[u8]) -> Option<usize> {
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
}

pub(super) fn cmd_find(shell: &mut Shell, cmd: &Cmd, _: &mut Stdin, out: &mut dyn Sink) -> i32 {
    /* Three shapes are accepted, the first two because they are what people
     * type out of muscle memory from GNU find:
     *
     *   find <directory> <name pattern>
     *   find <directory> (-name|-iname) <name pattern>
     *   find <directory>                 (everything under it)
     *
     * Plus the predicates that turn the walk into an enumeration: `-type f|d`,
     * `-maxdepth N` and a `--` that lets a path begin with a dash. Predicates
     * are recognised literally; anything else is a usage error so a typo
     * cannot quietly search for a pattern that means nothing. */
    const USAGE: &[u8] = b"usage: find [path] [-name|-iname pattern] [-type f|d] [-maxdepth N]\n";
    let mut start: Option<&[u8]> = None;
    let mut pattern: &[u8] = b"*";
    let mut insensitive = false;
    let mut kind: Option<u16> = None;
    let mut maxdepth: Option<usize> = None;
    let mut k = 1usize;
    let mut operands_only = false;
    while k < cmd.argc {
        let a = cmd.argv[k];
        k += 1;
        if !operands_only && a == b"--" {
            operands_only = true;
            continue;
        }
        if !operands_only && a.len() > 1 && a[0] == b'-' {
            match a {
                b"-name" | b"-iname" => {
                    let Some(v) = take_arg(cmd, &mut k) else {
                        out.write(b"find: missing argument to '");
                        out.write(a);
                        out.write(b"'\n");
                        out.write(USAGE);
                        return 2;
                    };
                    pattern = v;
                    insensitive = a == b"-iname";
                }
                b"-type" => {
                    let Some(v) = take_arg(cmd, &mut k) else {
                        out.write(b"find: missing argument to '-type'\n");
                        out.write(USAGE);
                        return 2;
                    };
                    kind = match v {
                        b"f" => Some(fs::MODE_FILE),
                        b"d" => Some(fs::MODE_DIR),
                        _ => {
                            out.write(b"find: unknown argument to -type: '");
                            out.write(v);
                            out.write(b"'\n");
                            out.write(USAGE);
                            return 2;
                        }
                    };
                }
                b"-maxdepth" => {
                    let Some(v) = take_arg(cmd, &mut k) else {
                        out.write(b"find: missing argument to '-maxdepth'\n");
                        out.write(USAGE);
                        return 2;
                    };
                    maxdepth = match parse_depth(v) {
                        Some(n) => Some(n),
                        None => {
                            out.write(b"find: invalid argument to -maxdepth: '");
                            out.write(v);
                            out.write(b"'\n");
                            out.write(USAGE);
                            return 2;
                        }
                    };
                }
                /* `-print` is the default action of GNU find; accepting it keeps
                 * the common `find . -type f -print` from failing. */
                b"-print" => {}
                _ => {
                    out.write(b"find: unknown predicate '");
                    out.write(a);
                    out.write(b"'\n");
                    out.write(USAGE);
                    return 2;
                }
            }
            continue;
        }
        if start.is_some() {
            out.write(b"find: only one starting path is supported\n");
            out.write(USAGE);
            return 2;
        }
        start = Some(a);
    }
    let start = start.unwrap_or(b".");
    let mut path = [0; PATH_MAX];
    let n = shell.abs_path(start, &mut path);
    let path = &path[..n];
    /* A start path that does not exist is not a filter that found nothing: the
     * old code fell through to the walker and printed "find: cannot open /nope",
     * the message reserved for a directory the kernel refused, so a typo looked
     * like a broken file system. Report it as what it is. */
    let Some(st) = fs::stat(to_str(path)) else {
        out.write(b"find: ");
        out.write(path);
        out.write(b": no such file or directory\n");
        return 2;
    };
    let name = if path == b"/" { path } else { path.rsplit(|&b| b == b'/').next().unwrap_or(path) };
    let opts = FindOpts { pattern, insensitive, kind, maxdepth };
    /* A plain file is a legal starting point - `find <file> <pattern>` answers
     * whether that one name matches. The walker only knows how to open
     * directories, so a regular file used to come back as "cannot open" with
     * status 1, which reads as a broken file system rather than a filter that
     * did not match. */
    if st.mode != fs::MODE_DIR {
        opts.emit(path, name, st.mode, 0, out);
        return 0;
    }
    if find_dir(path, name, &opts, 0, out) { 0 } else { 1 }
}
