//! Directory stack builtins: `pushd`, `popd` and `dirs`.
//!
//! The current directory always lives in `Shell::cwd`; saved directories sit
//! in a small fixed stack (`dir_stack[0]` is the most recently pushed entry).
//! `pushd DIR` remembers the old cwd and changes into DIR, `popd` returns to
//! the saved directory, and `dirs` prints the logical stack with `~`
//! abbreviation unless `-l` is given. `+N`/`-N` index from the top/bottom of
//! the combined stack (current directory first), matching bash.

use super::{to_str, Cmd, Sink, Shell, Stdin, PATH_MAX};

fn puts(out: &mut dyn Sink, s: &str) {
    out.write(s.as_bytes());
}

fn putb(out: &mut dyn Sink, b: &[u8]) {
    out.write(b);
}

fn putc(out: &mut dyn Sink, c: u8) {
    out.write(&[c]);
}

fn put_uint(out: &mut dyn Sink, mut n: usize) {
    let mut tmp = [0u8; 24];
    let mut i = 0usize;
    if n == 0 {
        putc(out, b'0');
        return;
    }
    while n > 0 && i < tmp.len() {
        tmp[i] = b'0' + (n % 10) as u8;
        n /= 10;
        i += 1;
    }
    while i > 0 {
        i -= 1;
        putc(out, tmp[i]);
    }
}

fn stack_entry<'a>(shell: &'a Shell, idx: usize) -> Option<&'a [u8]> {
    if idx == 0 {
        Some(&shell.cwd[..shell.cwd_len])
    } else if idx <= shell.dir_stack_count {
        let n = shell.dir_stack_len[idx - 1];
        Some(&shell.dir_stack[idx - 1][..n])
    } else {
        None
    }
}

fn total_entries(shell: &Shell) -> usize {
    1 + shell.dir_stack_count
}

fn save_cwd(shell: &mut Shell, path: &[u8]) -> bool {
    if shell.dir_stack_count >= super::DIR_STACK_MAX {
        return false;
    }
    let mut k = shell.dir_stack_count;
    while k > 0 {
        shell.dir_stack[k] = shell.dir_stack[k - 1];
        shell.dir_stack_len[k] = shell.dir_stack_len[k - 1];
        k -= 1;
    }
    let n = path.len().min(PATH_MAX);
    shell.dir_stack[0][..n].copy_from_slice(&path[..n]);
    shell.dir_stack_len[0] = n;
    shell.dir_stack_count += 1;
    true
}

fn drop_saved(shell: &mut Shell, idx: usize) {
    /* idx is the saved-stack index (0-based, without the current cwd). */
    let mut k = idx;
    while k + 1 < shell.dir_stack_count {
        shell.dir_stack[k] = shell.dir_stack[k + 1];
        shell.dir_stack_len[k] = shell.dir_stack_len[k + 1];
        k += 1;
    }
    shell.dir_stack_count -= 1;
}

fn set_cwd(shell: &mut Shell, path: &[u8]) {
    let mut prev = [0u8; PATH_MAX];
    let prev_len = shell.cwd_len;
    prev[..prev_len].copy_from_slice(&shell.cwd[..prev_len]);
    let n = path.len().min(PATH_MAX);
    shell.cwd[..n].copy_from_slice(&path[..n]);
    shell.cwd_len = n;
    shell.set_var(b"OLDPWD", &prev[..prev_len]);
    shell.set_var(b"PWD", &path[..n]);
}

use crate::fs;

fn home_abbrev<'a>(shell: &Shell, path: &'a [u8], buf: &'a mut [u8; PATH_MAX]) -> &'a [u8] {
    if let Some(home) = shell.get_var(b"HOME") {
        if !home.is_empty() && path.starts_with(home) {
            if path.len() == home.len() {
                buf[0] = b'~';
                return &buf[..1];
            }
            if path[home.len()] == b'/' {
                buf[0] = b'~';
                let rest = path.len() - home.len();
                let n = (1 + rest).min(PATH_MAX);
                buf[1..n].copy_from_slice(&path[home.len()..home.len() + n - 1]);
                return &buf[..n];
            }
        }
    }
    path
}

fn print_one(shell: &Shell, out: &mut dyn Sink, idx: usize, long: bool) {
    let Some(path) = stack_entry(shell, idx) else { return; };
    if long {
        putb(out, path);
    } else {
        let mut buf = [0u8; PATH_MAX];
        let shown = home_abbrev(shell, path, &mut buf);
        putb(out, shown);
    }
}

/// mode: 0 = space separated, 1 = one per line (-p), 2 = numbered (-v).
fn print_stack(shell: &Shell, out: &mut dyn Sink, long: bool, mode: u8) {
    let total = total_entries(shell);
    if mode == 1 {
        for idx in 0..total {
            print_one(shell, out, idx, long);
            putc(out, b'\n');
        }
        return;
    }
    if mode == 2 {
        for idx in 0..total {
            if idx < 10 {
                puts(out, " ");
            }
            put_uint(out, idx);
            puts(out, "  ");
            print_one(shell, out, idx, long);
            putc(out, b'\n');
        }
        return;
    }
    for idx in 0..total {
        if idx > 0 {
            putc(out, b' ');
        }
        print_one(shell, out, idx, long);
    }
    putc(out, b'\n');
}

fn parse_index(tok: &[u8], total: usize) -> Option<usize> {
    if tok.len() < 2 || (tok[0] != b'+' && tok[0] != b'-') {
        return None;
    }
    let mut n = 0usize;
    for &c in &tok[1..] {
        if !(b'0'..=b'9').contains(&c) {
            return None;
        }
        n = n.saturating_mul(10).saturating_add((c - b'0') as usize);
    }
    if tok[0] == b'+' {
        if n < total { Some(n) } else { None }
    } else if n < total {
        Some(total - 1 - n)
    } else {
        None
    }
}

fn usage_err(prog: &str, out: &mut dyn Sink) -> i32 {
    puts(out, prog);
    puts(out, ": usage: ");
    if prog == "dirs" {
        puts(out, "dirs [-clpv] [+N] [-N]\n");
    } else if prog == "pushd" {
        puts(out, "pushd [-n] [+N | -N | dir]\n");
    } else {
        puts(out, "popd [-n] [+N | -N]\n");
    }
    2
}

/// `pushd [-n] [dir | +N | -N]`
pub(super) fn cmd_pushd(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut no_cd = false;
    let mut operand: Option<&[u8]> = None;
    let mut opts_done = false;
    for k in 1..cmd.argc {
        let a = cmd.argv[k];
        if !opts_done && a == b"--" {
            opts_done = true;
            continue;
        }
        if !opts_done && a == b"-n" {
            no_cd = true;
            continue;
        }
        if !opts_done && a == b"--help" {
            puts(out, "pushd: pushd [-n] [+N | -N | dir]\n");
            puts(out, "Add directories to the stack, or rotate the stack.\n");
            return 0;
        }
        if !opts_done && a == b"--version" {
            puts(out, "pushd (Novus OS nsh) 1.0\n");
            return 0;
        }
        if !opts_done && a.len() > 1 && a[0] == b'-' && a != b"-" && !(a.len() > 1 && (b'0'..=b'9').contains(&a[1])) {
            puts(out, "pushd: ");
            putb(out, a);
            puts(out, ": invalid option\n");
            return usage_err("pushd", out);
        }
        if operand.is_none() {
            operand = Some(a);
        } else {
            puts(out, "pushd: too many arguments\n");
            return 1;
        }
    }
    let total = total_entries(shell);
    match operand {
        None => {
            if shell.dir_stack_count == 0 {
                puts(out, "pushd: no other directory\n");
                return 1;
            }
            let mut old = [0u8; PATH_MAX];
            let old_len = shell.cwd_len;
            old[..old_len].copy_from_slice(&shell.cwd[..old_len]);
            let prev_n = shell.dir_stack_len[0];
            let mut prev = [0u8; PATH_MAX];
            prev[..prev_n].copy_from_slice(&shell.dir_stack[0][..prev_n]);
            set_cwd(shell, &prev[..prev_n]);
            shell.dir_stack[0][..old_len].copy_from_slice(&old[..old_len]);
            shell.dir_stack_len[0] = old_len;
            print_stack(shell, out, false, 0);
            0
        }
        Some(tok) if tok.len() >= 2 && (tok[0] == b'+' || tok[0] == b'-') && tok[1..].iter().all(|c| (b'0'..=b'9').contains(c)) => {
            if shell.dir_stack_count == 0 {
                puts(out, "pushd: directory stack empty\n");
                return 1;
            }
            let Some(idx) = parse_index(tok, total) else {
                puts(out, "pushd: ");
                putb(out, tok);
                puts(out, ": directory stack index out of range\n");
                return 1;
            };
            if idx == 0 {
                print_stack(shell, out, false, 0);
                return 0;
            }
            /* Rotate left by idx: entry idx becomes current, the entries
             * before it move to the back; rotate right for -N. */
            let mut entries = [[0u8; PATH_MAX]; super::DIR_STACK_MAX + 1];
            let mut lens = [0usize; super::DIR_STACK_MAX + 1];
            for j in 0..total {
                let p = stack_entry(shell, j).unwrap();
                lens[j] = p.len();
                entries[j][..p.len()].copy_from_slice(p);
            }
            let mut new = [[0u8; PATH_MAX]; super::DIR_STACK_MAX + 1];
            let mut newl = [0usize; super::DIR_STACK_MAX + 1];
            let right = tok[0] == b'-';
            let shift = if right { total - idx } else { idx };
            for j in 0..total {
                let src = if right { (j + total - (shift % total)) % total } else { (j + shift) % total };
                new[j] = entries[src];
                newl[j] = lens[src];
            }
            set_cwd(shell, &new[0][..newl[0]]);
            shell.dir_stack_count = total - 1;
            for j in 1..total {
                let n = newl[j];
                shell.dir_stack[j - 1][..n].copy_from_slice(&new[j][..n]);
                shell.dir_stack_len[j - 1] = n;
            }
            print_stack(shell, out, false, 0);
            0
        }
        Some(dir) => {
            if !no_cd {
                let mut abs = [0u8; PATH_MAX];
                let n = shell.abs_path(dir, &mut abs);
                if n == 0 {
                    puts(out, "pushd: path too long\n");
                    return 1;
                }
                let ap = to_str(&abs[..n]);
                match fs::stat(ap) {
                    Some(st) if st.mode == fs::MODE_DIR => {}
                    Some(_) => {
                        puts(out, "pushd: ");
                        putb(out, dir);
                        puts(out, ": Not a directory\n");
                        return 1;
                    }
                    None => {
                        puts(out, "pushd: ");
                        putb(out, dir);
                        puts(out, ": No such file or directory\n");
                        return 1;
                    }
                }
                let mut old = [0u8; PATH_MAX];
                let old_len = shell.cwd_len;
                old[..old_len].copy_from_slice(&shell.cwd[..old_len]);
                if !save_cwd(shell, &old[..old_len]) {
                    puts(out, "pushd: directory stack full\n");
                    return 1;
                }
                set_cwd(shell, &abs[..n]);
            } else {
                let mut abs = [0u8; PATH_MAX];
                let n = shell.abs_path(dir, &mut abs);
                if n == 0 {
                    puts(out, "pushd: path too long\n");
                    return 1;
                }
                match fs::stat(to_str(&abs[..n])) {
                    Some(st) if st.mode == fs::MODE_DIR => {}
                    Some(_) => {
                        puts(out, "pushd: ");
                        putb(out, dir);
                        puts(out, ": Not a directory\n");
                        return 1;
                    }
                    None => {
                        puts(out, "pushd: ");
                        putb(out, dir);
                        puts(out, ": No such file or directory\n");
                        return 1;
                    }
                }
                if !save_cwd(shell, &abs[..n]) {
                    puts(out, "pushd: directory stack full\n");
                    return 1;
                }
            }
            print_stack(shell, out, false, 0);
            0
        }
    }
}

/// `popd [-n] [+N | -N]`
pub(super) fn cmd_popd(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut no_cd = false;
    let mut operand: Option<&[u8]> = None;
    let mut opts_done = false;
    for k in 1..cmd.argc {
        let a = cmd.argv[k];
        if !opts_done && a == b"--" {
            opts_done = true;
            continue;
        }
        if !opts_done && a == b"-n" {
            no_cd = true;
            continue;
        }
        if !opts_done && a == b"--help" {
            puts(out, "popd: popd [-n] [+N | -N]\n");
            puts(out, "Remove entries from the directory stack.\n");
            return 0;
        }
        if !opts_done && a == b"--version" {
            puts(out, "popd (Novus OS nsh) 1.0\n");
            return 0;
        }
        if !opts_done && a.len() > 1 && a[0] == b'-' && a != b"-" && !(b'0'..=b'9').contains(&a[1]) {
            puts(out, "popd: ");
            putb(out, a);
            puts(out, ": invalid option\n");
            return usage_err("popd", out);
        }
        if operand.is_none() {
            operand = Some(a);
        } else {
            puts(out, "popd: too many arguments\n");
            return 1;
        }
    }
    let total = total_entries(shell);
    let idx;
    match operand {
        None => {
            if shell.dir_stack_count == 0 {
                puts(out, "popd: directory stack empty\n");
                return 1;
            }
            idx = 0;
        }
        Some(tok) if tok.len() >= 2 && (tok[0] == b'+' || tok[0] == b'-') && tok[1..].iter().all(|c| (b'0'..=b'9').contains(c)) => {
            if shell.dir_stack_count == 0 {
                puts(out, "popd: directory stack empty\n");
                return 1;
            }
            match parse_index(tok, total) {
                Some(v) => idx = v,
                None => {
                    puts(out, "popd: ");
                    putb(out, tok);
                    puts(out, ": directory stack index out of range\n");
                    return 1;
                }
            }
        }
        Some(a) => {
            puts(out, "popd: ");
            putb(out, a);
            puts(out, ": invalid option\n");
            return usage_err("popd", out);
        }
    }
    if idx == 0 {
        if no_cd {
            /* -n removes the current entry without changing directory. */
            if shell.dir_stack_count == 0 {
                puts(out, "popd: directory stack empty\n");
                return 1;
            }
            let top_n = shell.dir_stack_len[0];
            let mut newcur = [0u8; PATH_MAX];
            newcur[..top_n].copy_from_slice(&shell.dir_stack[0][..top_n]);
            drop_saved(shell, 0);
            set_cwd(shell, &newcur[..top_n]);
        } else {
            let p_n = shell.dir_stack_len[0];
            let mut prev = [0u8; PATH_MAX];
            prev[..p_n].copy_from_slice(&shell.dir_stack[0][..p_n]);
            drop_saved(shell, 0);
            set_cwd(shell, &prev[..p_n]);
        }
    } else {
        drop_saved(shell, idx - 1);
    }
    print_stack(shell, out, false, 0);
    0
}

/// `dirs [-clpv] [+N | -N]`
pub(super) fn cmd_dirs(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut clear = false;
    let mut long = false;
    let mut mode = 0u8;
    let mut idx_arg: Option<&[u8]> = None;
    for k in 1..cmd.argc {
        let a = cmd.argv[k];
        if a == b"--" {
            continue;
        }
        if a.len() >= 2 && (a[0] == b'+' || a[0] == b'-') && a[1..].iter().all(|c| (b'0'..=b'9').contains(c)) {
            if idx_arg.is_some() {
                puts(out, "dirs: too many arguments\n");
                return 1;
            }
            idx_arg = Some(a);
            continue;
        }
        if a.len() >= 2 && a[0] == b'-' {
            if a == b"--help" {
                puts(out, "dirs: dirs [-clpv] [+N] [-N]\n");
                puts(out, "Display the list of currently remembered directories.\n");
                return 0;
            }
            if a == b"--version" {
                puts(out, "dirs (Novus OS nsh) 1.0\n");
                return 0;
            }
            /* bash's getopt loop treats one option per argument only; an
             * unrecognized or combined switch is reported as an invalid
             * number with the short usage line. */
            if a.len() != 2 {
                puts(out, "dirs: ");
                putb(out, a);
                puts(out, ": invalid number\n");
                return usage_err("dirs", out);
            }
            match a[1] {
                b'c' => clear = true,
                b'l' => long = true,
                b'p' => mode = 1,
                b'v' => mode = 2,
                _ => {
                    puts(out, "dirs: ");
                    putb(out, a);
                    puts(out, ": invalid number\n");
                    return usage_err("dirs", out);
                }
            }
            continue;
        }
        puts(out, "dirs: ");
        putb(out, a);
        puts(out, ": invalid number\n");
        return usage_err("dirs", out);
    }
    if clear {
        shell.dir_stack_count = 0;
        return 0;
    }
    let total = total_entries(shell);
    if let Some(tok) = idx_arg {
        match parse_index(tok, total) {
            Some(idx) => {
                print_one(shell, out, idx, long);
                putc(out, b'\n');
                0
            }
            None => {
                /* The raw digits after the sign are shown, matching bash. */
                puts(out, "dirs: ");
                putb(out, &tok[1..]);
                puts(out, ": directory stack index out of range\n");
                1
            }
        }
    } else {
        print_stack(shell, out, long, mode);
        0
    }
}
