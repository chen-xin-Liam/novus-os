//! Read-only text and path search builtins.
use super::{to_str, Cmd, Shell, Sink, Stdin, PATH_MAX, WORD_MAX};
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

fn grep_file(fd: u64, needle: &[u8], insensitive: bool, out: &mut dyn Sink) -> Result<bool, ()> {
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
    let mut hit = pattern.is_empty();
    matched = 0;
    loop {
        let n = fs::read(fd, &mut buf);
        if n < 0 {
            return Err(());
        }
        if n == 0 {
            if pos > start && hit {
                emit_line(fd, start, pos, out)?;
                out.write(b"\n");
                any = true;
            }
            return Ok(any);
        }
        let resume = pos + n;
        let mut reread = false;
        for &byte in &buf[..n as usize] {
            pos += 1;
            if byte == b'\n' {
                if hit {
                    emit_line(fd, start, pos, out)?;
                    reread = true;
                    any = true;
                }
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

pub(super) fn cmd_grep(shell: &mut Shell, cmd: &Cmd, _: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let insensitive = cmd.argc == 4 && cmd.argv[1] == b"-i";
    let index = if insensitive { 2 } else { 1 };
    if cmd.argc != index + 2 {
        out.write(b"usage: grep [-i] <text> <file>\n");
        return 2;
    }
    let mut path = [0; PATH_MAX];
    let n = shell.abs_path(cmd.argv[index + 1], &mut path);
    let Some(fd) = fs::open(to_str(&path[..n]), false) else {
        out.write(b"grep: cannot open file\n");
        return 2;
    };
    let result = grep_file(fd, cmd.argv[index], insensitive, out);
    fs::close(fd);
    match result {
        Ok(true) => 0,
        Ok(false) => 1,
        Err(()) => {
            out.write(b"grep: cannot read file\n");
            2
        }
    }
}

const FIND_DEPTH: usize = 8;

fn name_matches(name: &[u8], pattern: &[u8]) -> bool {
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
            Some(&byte) if byte == b'?' || byte == name[i] => {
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

fn emit_path(path: &[u8], name: &[u8], pattern: &[u8], out: &mut dyn Sink) {
    if name_matches(name, pattern) {
        out.write(path);
        out.write(b"\n");
    }
}

fn find_dir(path: &[u8], name: &[u8], pattern: &[u8], depth: usize, out: &mut dyn Sink) -> bool {
    let Some(fd) = fs::opendir(to_str(path)) else {
        out.write(b"find: cannot open ");
        out.write(path);
        out.write(b"\n");
        return false;
    };
    emit_path(path, name, pattern, out);
    let mut ok = true;
    if depth < FIND_DEPTH {
        loop {
            let entry = match fs::readdir(fd) {
                Some(Some(entry)) => entry,
                Some(None) => break,
                None => {
                    out.write(b"find: cannot read directory ");
                    out.write(path);
                    out.write(b"\n");
                    ok = false;
                    break;
                }
            };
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
                ok &= find_dir(&child[..end], name, pattern, depth + 1, out);
            } else {
                emit_path(&child[..end], name, pattern, out);
            }
        }
    }
    fs::close(fd);
    ok
}

pub(super) fn cmd_find(shell: &mut Shell, cmd: &Cmd, _: &mut Stdin, out: &mut dyn Sink) -> i32 {
    if cmd.argc != 3 {
        out.write(b"usage: find <directory> <name pattern>\n");
        return 2;
    }
    let mut path = [0; PATH_MAX];
    let n = shell.abs_path(cmd.argv[1], &mut path);
    let path = &path[..n];
    let name = if path == b"/" { path } else { path.rsplit(|&b| b == b'/').next().unwrap_or(path) };
    if find_dir(path, name, cmd.argv[2], 0, out) { 0 } else { 1 }
}
