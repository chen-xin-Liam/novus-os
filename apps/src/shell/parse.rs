//! Tokeniser for a single pipeline stage.
//!
//! Turns a byte slice (one `|`-separated segment) into a [`Cmd`] whose
//! argument vector and redirection paths point into the caller-supplied
//! scratch buffer. Handles single/double quotes, backslash escapes, the
//! `$VAR` and `$(...)` expansions, `*`/`?` globbing, and the `<` `>` `>>`
//! redirection markers.

use super::path;
use super::{to_str, Capture, Cmd, MAX_ARGS, Shell, PATH_MAX};
use crate::fs;

fn is_var_char(c: u8) -> bool {
    (c >= b'a' && c <= b'z')
        || (c >= b'A' && c <= b'Z')
        || (c >= b'0' && c <= b'9')
        || c == b'_'
}

/// Bytes a backslash may escape inside double quotes (POSIX 2.2.3). The shell
/// has no backtick substitution yet, but the list is kept complete so adding
/// it later does not have to touch the quoting rule as well.
fn is_dq_escape(c: u8) -> bool {
    c == b'$' || c == b'`' || c == b'"' || c == b'\\'
}

/// Append the decimal form of `v`; `$?` expands through this.
fn push_int(
    w: &mut [u8; PATH_MAX],
    q: &mut [bool; PATH_MAX],
    wlen: &mut usize,
    v: i32,
    quoted: bool,
) {
    let mut tmp = [0u8; 12];
    let mut n = 0usize;
    let mut mag = v as i64;
    if mag < 0 {
        mag = -mag;
    }
    if mag == 0 {
        tmp[0] = b'0';
        n = 1;
    }
    while mag > 0 {
        tmp[n] = b'0' + (mag % 10) as u8;
        mag /= 10;
        n += 1;
    }
    if v < 0 {
        push_char(w, q, wlen, b'-', quoted);
    }
    while n > 0 {
        n -= 1;
        push_char(w, q, wlen, tmp[n], quoted);
    }
}

fn push_bytes(scratch: &mut [u8], spos: &mut usize, b: &[u8]) -> (usize, usize) {
    let start = *spos;
    let mut k = 0;
    while k < b.len() && *spos < scratch.len() {
        scratch[*spos] = b[k];
        *spos += 1;
        k += 1;
    }
    (start, *spos)
}

/// Append one byte to the current word, remembering whether it was quoted.
///
/// The quoting mask is what lets [`add_arg_with_glob`] tell a wildcard the
/// user typed from one a `'...'`, `"..."` or `\` turned into a literal, and
/// it is kept byte-for-byte aligned with `w` so the UTF-8 tail trim in
/// [`finish_word`] needs no separate bookkeeping.
fn push_char(
    w: &mut [u8; PATH_MAX],
    q: &mut [bool; PATH_MAX],
    wlen: &mut usize,
    c: u8,
    quoted: bool,
) {
    if *wlen < PATH_MAX {
        w[*wlen] = c;
        q[*wlen] = quoted;
        *wlen += 1;
    }
}

fn add_arg_with_glob(
    shell: &mut Shell,
    word: &[u8],
    glob: bool,
    scratch: &mut [u8],
    spos: &mut usize,
    offs: &mut [(usize, usize); MAX_ARGS],
    argc: &mut usize,
) {
    /* `glob` is decided by the tokeniser from the *quoting mask*: a `*` or
     * `?` the user quoted, or escaped with a backslash, is a literal byte.
     * Matching on the finished bytes alone made `echo "*"`, `ls 'a*'` and -
     * far worse - `rm "*.txt"` expand, so a quoted name deleted every file
     * the pattern happened to match. */
    if !glob {
        if *argc < MAX_ARGS {
            offs[*argc] = push_bytes(scratch, spos, word);
            *argc += 1;
        }
        return;
    }

    let (dir, pat) = path::split(word);
    let mut base = [0u8; super::path::PATH_MAX];
    let base_len = if dir.is_empty() {
        shell.abs_path(b".", &mut base)
    } else {
        shell.abs_path(dir, &mut base)
    };
    let bstr = to_str(&base[..base_len]);

    let mut matched = 0usize;
    if let Some(fd) = fs::opendir(bstr) {
        while let Some(Some(e)) = fs::readdir(fd) {
            let nm = e.name().as_bytes();
            /* Wildcards never see the two synthetic entries, and (as in every
             * POSIX shell) a leading dot must be spelled out in the pattern:
             * "echo *" used to print ".  ..  a.txt" because the VFS walk hands
             * those names back and "*" matches any run. */
            let dot = nm.first() == Some(&b'.');
            if dot && (nm == b"." || nm == b"..") {
                continue;
            }
            if dot && pat.first() != Some(&b'.') {
                continue;
            }
            if path::glob_match(pat, nm) {
                let mut full = [0u8; super::path::PATH_MAX];
                let mut fl = 0usize;
                if !dir.is_empty() {
                    for &b in dir.iter().take(super::path::PATH_MAX - 1) {
                        full[fl] = b;
                        fl += 1;
                    }
                    if fl < super::path::PATH_MAX - 1 {
                        full[fl] = b'/';
                        fl += 1;
                    }
                }
                for &b in e.name().as_bytes().iter().take(super::path::PATH_MAX - fl - 1) {
                    full[fl] = b;
                    fl += 1;
                }
                if *argc < MAX_ARGS {
                    offs[*argc] = push_bytes(scratch, spos, &full[..fl]);
                    *argc += 1;
                }
                matched += 1;
            }
        }
        /* Every glob expansion opens the directory; the shell lives for the
         * whole session and the kernel's fd table holds 16 entries. */
        fs::close(fd);
    }
    if matched > 0 {
        return;
    }
    // No matches: keep the literal word, as POSIX shells do.
    if *argc < MAX_ARGS {
        offs[*argc] = push_bytes(scratch, spos, word);
        *argc += 1;
    }
}

#[allow(clippy::too_many_arguments)]
fn finish_word(
    w: &mut [u8; PATH_MAX],
    wlen: &mut usize,
    q: &[bool; PATH_MAX],
    saw_quote: &mut bool,
    redir_mode: &mut u8,
    shell: &mut Shell,
    scratch: &mut [u8],
    spos: &mut usize,
    offs: &mut [(usize, usize); MAX_ARGS],
    argc: &mut usize,
    in_off: &mut Option<(usize, usize)>,
    out_off: &mut Option<(usize, usize)>,
    append_flag: &mut bool,
    too_long: &mut bool,
) {
    if *wlen >= PATH_MAX {
        *too_long = true;
    }
    if *wlen > 0 {
        /* The word buffer is capped in bytes; a multi-byte character may
         * have been cut at the cap. Drop the partial tail so every argv
         * entry is valid UTF-8. */
        if let Err(e) = core::str::from_utf8(&w[..*wlen]) {
            *wlen = e.valid_up_to();
        }
        if *redir_mode == 0 {
            /* Expand only when a wildcard survived unquoted. */
            let mut glob = false;
            let mut k = 0;
            while k < *wlen {
                if !q[k] && (w[k] == b'*' || w[k] == b'?') {
                    glob = true;
                    break;
                }
                k += 1;
            }
            add_arg_with_glob(shell, &w[..*wlen], glob, scratch, spos, offs, argc);
        } else {
            let o = push_bytes(scratch, spos, &w[..*wlen]);
            match *redir_mode {
                1 => *in_off = Some(o),
                2 | 3 => {
                    *out_off = Some(o);
                    *append_flag = *redir_mode == 3;
                }
                _ => {}
            }
            *redir_mode = 0;
        }
        for b in w.iter_mut() {
            *b = 0;
        }
        *wlen = 0;
        *saw_quote = false;
    } else {
        /* `echo a "" b` must keep the middle field: an empty word that came
         * from quotes is still an argument, and dropping it silently shifted
         * every following argument one slot left. */
        if *saw_quote && *redir_mode == 0 && *argc < MAX_ARGS {
            offs[*argc] = push_bytes(scratch, spos, b"");
            *argc += 1;
        }
        *saw_quote = false;
        *redir_mode = 0;
    }
}

/// Parse one segment (no top-level `|`) into a [`Cmd`].
pub fn parse_command<'a>(shell: &mut Shell, seg: &[u8], scratch: &'a mut [u8]) -> Cmd<'a> {
    let mut cmd = Cmd::new();
    let mut w = [0u8; PATH_MAX];
    let mut q = [false; PATH_MAX];
    let mut wlen = 0usize;
    let mut saw_quote = false;
    let mut in_word = false;
    let mut in_single = false;
    let mut in_double = false;
    let mut spos = 0usize;
    let mut redir_mode = 0u8;
    let mut too_long = false;

    let mut offs: [(usize, usize); MAX_ARGS] = [(0, 0); MAX_ARGS];
    let mut argc = 0usize;
    let mut in_off: Option<(usize, usize)> = None;
    let mut out_off: Option<(usize, usize)> = None;
    let mut append_flag = false;

    let len = seg.len();
    let mut i = 0usize;

    while i < len {
        let c = seg[i];
        if in_single {
            if c == b'\'' {
                in_single = false;
                in_word = true;
            } else {
                push_char(&mut w, &mut q, &mut wlen, c, true);
                in_word = true;
            }
            i += 1;
            continue;
        }
        if in_double {
            if c == b'"' {
                in_double = false;
                in_word = true;
            } else if c == b'$' && i + 1 < len && seg[i + 1] == b'(' {
                finish_subst(shell, seg, &mut i, &mut w, &mut q, &mut wlen, true);
                in_word = true;
                continue;
            } else if c == b'$' {
                i = expand_var(shell, seg, i, &mut w, &mut q, &mut wlen, true);
                in_word = true;
                continue;
            } else if c == b'\\' && i + 1 < len && seg[i + 1] == b'\n' {
                /* Backslash-newline is a line continuation: both bytes go,
                 * even between double quotes (POSIX 2.2.3). */
                i += 2;
                in_word = true;
                continue;
            } else if c == b'\\' && i + 1 < len && is_dq_escape(seg[i + 1]) {
                push_char(&mut w, &mut q, &mut wlen, seg[i + 1], true);
                i += 2;
                in_word = true;
                continue;
            } else {
                /* Every other backslash between double quotes is a literal
                 * backslash. Eating it for any following byte turned
                 * `echo "C:\Users"` into `C:Users` and `echo "a\bc"` into
                 * `abc`, which is not what a POSIX shell does. */
                push_char(&mut w, &mut q, &mut wlen, c, true);
                in_word = true;
            }
            i += 1;
            continue;
        }

        // Normal (unquoted) state.
        if c == b' ' || c == b'\t' || c == b'\r' || c == b'\n' {
            if in_word {
                finish_word(
                    &mut w, &mut wlen, &q, &mut saw_quote, &mut redir_mode, shell, scratch,
                    &mut spos, &mut offs, &mut argc, &mut in_off, &mut out_off, &mut append_flag, &mut too_long,
                );
            }
            i += 1;
            continue;
        }
        if c == b'\'' {
            in_single = true;
            saw_quote = true;
            in_word = true;
            i += 1;
            continue;
        }
        if c == b'"' {
            in_double = true;
            saw_quote = true;
            in_word = true;
            i += 1;
            continue;
        }
        if c == b'$' {
            if i + 1 < len && seg[i + 1] == b'(' {
                finish_subst(shell, seg, &mut i, &mut w, &mut q, &mut wlen, false);
                in_word = true;
                continue;
            }
            i = expand_var(shell, seg, i, &mut w, &mut q, &mut wlen, false);
            in_word = true;
            continue;
        }
        if c == b'\\' && i + 1 < len && seg[i + 1] == b'\n' {
            /* Line continuation outside quotes: drop the pair. */
            i += 2;
            continue;
        }
        if c == b'\\' && i + 1 < len {
            push_char(&mut w, &mut q, &mut wlen, seg[i + 1], true);
            i += 2;
            in_word = true;
            continue;
        }
        if c == b'<' {
            if in_word {
                finish_word(
                    &mut w, &mut wlen, &q, &mut saw_quote, &mut redir_mode, shell, scratch,
                    &mut spos, &mut offs, &mut argc, &mut in_off, &mut out_off, &mut append_flag, &mut too_long,
                );
                /* finish_word emptied the word buffer, so the next
                 * whitespace must not run it again: the empty-word path in
                 * finish_word clears redir_mode, which silently turned
                 * "cmd < file" into "cmd file" with no input redirection. */
                in_word = false;
            }
            redir_mode = 1;
            i += 1;
            continue;
        }
        if c == b'>' {
            if in_word {
                finish_word(
                    &mut w, &mut wlen, &q, &mut saw_quote, &mut redir_mode, shell, scratch,
                    &mut spos, &mut offs, &mut argc, &mut in_off, &mut out_off, &mut append_flag, &mut too_long,
                );
            }
            /* Same as '<': drop in_word so the space after ">" cannot
             * re-enter finish_word with an empty buffer and wipe the
             * pending redirect ("echo hi > /a" used to print "hi /a"). */
            in_word = false;
            if i + 1 < len && seg[i + 1] == b'>' {
                redir_mode = 3;
                i += 2;
            } else {
                redir_mode = 2;
                i += 1;
            }
            continue;
        }
        push_char(&mut w, &mut q, &mut wlen, c, false);
        in_word = true;
        i += 1;
    }
    if in_word {
        finish_word(
            &mut w, &mut wlen, &q, &mut saw_quote, &mut redir_mode, shell, scratch, &mut spos,
            &mut offs, &mut argc, &mut in_off, &mut out_off, &mut append_flag, &mut too_long,
        );
    }

    for k in 0..argc {
        cmd.argv[k] = &scratch[offs[k].0..offs[k].1];
    }
    cmd.too_long = too_long;
    cmd.argc = argc;
    if let Some(o) = in_off {
        cmd.redir_in = Some(&scratch[o.0..o.1]);
    }
    if let Some(o) = out_off {
        cmd.redir_out = Some(&scratch[o.0..o.1]);
        cmd.append = append_flag;
    }
    cmd
}

/// Run `$(...)` starting at a `$` that precedes `(`; advances `i` past the
/// closing `)`. The result is appended to `w`.
#[allow(clippy::too_many_arguments)]
fn finish_subst(
    shell: &mut Shell,
    seg: &[u8],
    i: &mut usize,
    w: &mut [u8; PATH_MAX],
    q: &mut [bool; PATH_MAX],
    wlen: &mut usize,
    quoted: bool,
) {
    let start = *i;
    let mut depth = 1usize;
    let mut j = start + 2;
    let len = seg.len();
    while j < len && depth > 0 {
        if seg[j] == b'(' {
            depth += 1;
        } else if seg[j] == b')' {
            depth -= 1;
            if depth == 0 {
                break;
            }
        }
        j += 1;
    }
    if depth == 0 {
        let inner = &seg[start + 2..j];
        let mut cap = Capture::new();
        shell.run_subst(inner, &mut cap);
        let mut dlen = cap.len;
        if dlen > 0 && cap.buf[dlen - 1] == b'\n' {
            dlen -= 1;
        }
        /* A substitution inside quotes feeds literal text; unquoted it is
         * still eligible for wildcard expansion, exactly like a POSIX shell
         * (the result is not field-split here - see the module header). */
        let mut k = 0;
        while k < dlen && *wlen < PATH_MAX {
            push_char(w, q, wlen, cap.buf[k], quoted);
            k += 1;
        }
        *i = j + 1;
    } else {
        push_char(w, q, wlen, b'$', quoted);
        *i = start + 1;
    }
}

/// Expand `$NAME` starting at a `$`; advances `i` past the name.
#[allow(clippy::too_many_arguments)]
fn expand_var(
    shell: &mut Shell,
    seg: &[u8],
    i: usize,
    w: &mut [u8; PATH_MAX],
    q: &mut [bool; PATH_MAX],
    wlen: &mut usize,
    quoted: bool,
) -> usize {
    let mut j = i + 1;
    let len = seg.len();
    if j < len && seg[j] == b'?' {
        /* `$?` is the exit status of the last command. It used to come out
         * as a literal `$?` because `?` is not a variable-name byte, so
         * `cmd; echo $?` - the one idiom every script uses - printed `$?`. */
        push_int(w, q, wlen, shell.last, quoted);
        return j + 1;
    }
    while j < len && is_var_char(seg[j]) {
        j += 1;
    }
    if j > i + 1 {
        let name = &seg[i + 1..j];
        if let Some(val) = shell.get_var(name) {
            /* "$var" must not glob; $var still may, so the flag travels
             * with the byte instead of being re-guessed later. */
            for &b in val.iter() {
                push_char(w, q, wlen, b, quoted);
            }
        }
        j
    } else {
        push_char(w, q, wlen, b'$', quoted);
        i + 1
    }
}
