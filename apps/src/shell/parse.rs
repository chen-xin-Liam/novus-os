//! Tokeniser for a single pipeline stage.
//!
//! Turns a byte slice (one `|`-separated segment) into a [`Cmd`] whose
//! argument vector and redirection paths point into the caller-supplied
//! scratch buffer. Handles single/double quotes, backslash escapes, the
//! `$VAR` and `$(...)` expansions, `*`/`?` globbing, and the `<` `>` `>>`
//! redirection markers.

use super::path;
use super::scan;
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

/// Append the decimal form of a 64-bit value; `$((...))` arithmetic results
/// expand through this.
fn push_i64(
    w: &mut [u8; PATH_MAX],
    q: &mut [bool; PATH_MAX],
    wlen: &mut usize,
    v: i64,
    quoted: bool,
) {
    let mut buf = [0u8; 24];
    let n = super::arith::fmt_i64(v, &mut buf);
    for &b in &buf[..n] {
        push_char(w, q, wlen, b, quoted);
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

/// Encode one code point for `$'\uHHHH'` / `$'\UHHHHHHHH'`. A surrogate
/// (`U+D800..U+DFFF`) or a value above `U+10FFFF` is not a valid Unicode
/// scalar and would not survive nsh's valid-UTF-8 argv rule (`finish_word`
/// drops everything from the first invalid byte on, which used to turn
/// `$'\uD800'` into an empty argument), so it becomes U+FFFD.
fn push_utf8_cp(
    w: &mut [u8; PATH_MAX],
    q: &mut [bool; PATH_MAX],
    wlen: &mut usize,
    cp: u32,
    quoted: bool,
) {
    let cp = if cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff) { 0xfffd } else { cp };
    if cp < 0x80 {
        push_char(w, q, wlen, cp as u8, quoted);
    } else if cp < 0x800 {
        push_char(w, q, wlen, (0xc0 | (cp >> 6)) as u8, quoted);
        push_char(w, q, wlen, (0x80 | (cp & 0x3f)) as u8, quoted);
    } else if cp < 0x10000 {
        push_char(w, q, wlen, (0xe0 | (cp >> 12)) as u8, quoted);
        push_char(w, q, wlen, (0x80 | ((cp >> 6) & 0x3f)) as u8, quoted);
        push_char(w, q, wlen, (0x80 | (cp & 0x3f)) as u8, quoted);
    } else {
        push_char(w, q, wlen, (0xf0 | (cp >> 18)) as u8, quoted);
        push_char(w, q, wlen, (0x80 | ((cp >> 12) & 0x3f)) as u8, quoted);
        push_char(w, q, wlen, (0x80 | ((cp >> 6) & 0x3f)) as u8, quoted);
        push_char(w, q, wlen, (0x80 | (cp & 0x3f)) as u8, quoted);
    }
}

/// Decode one bash ANSI-C string `$'...'` that starts at `i` (the `$`) and
/// append the decoded bytes to the current word as quoted text. Returns the
/// index just past the closing `'` (or `seg.len()` when it is unterminated;
/// `scan::check_syntax` refuses that case before the tokeniser runs).
///
/// Escapes follow bash (probe458a/b/c.sh, UTF-8 locale):
/// `\a \b \e \E \f \n \r \t \v \\ \' \" \?`, 1-3 digit octal `\nnn` (value
/// masked to a byte), 1-2 digit hex `\xHH`, 1-4 digit `\uHHHH`, 1-8 digit
/// `\UHHHHHHHH` (encoded as UTF-8), `\cX` = `X & 0x1f` with `\c?` = DEL and
/// `\c\\` = 0x1c. An escape with no digits (`\x`, `\u`, `\c` at end) or an
/// unknown letter (`\z`, `\X`) stays literal, backslash included. A NUL
/// (`\0`, `\x0`, `\u0000`) truncates the rest of the unit only: in
/// `x$'a\0b'y` bash keeps `xay`.
fn push_ansi_c(
    seg: &[u8],
    i: usize,
    w: &mut [u8; PATH_MAX],
    q: &mut [bool; PATH_MAX],
    wlen: &mut usize,
) -> usize {
    decode_ansi_c(seg, i + 2, true, w, q, wlen)
}

/// Escape decoder shared by `$'...'` and `${name@E}`.
///
/// `stop_at_quote = true` is the `$'...'` unit: a `'` ends the run (returns
/// the index just past it), `\c` followed by the closing `'` stays literal
/// (that quote is the terminator, not a control target), and a NUL byte
/// stops output for the rest of the unit by skipping ahead to that quote.
///
/// `stop_at_quote = false` is the whole value of `${name@E}`: there is no
/// closing quote, so `'` is plain data (and `\c'` is a control escape,
/// 0x07), the run ends at `seg.len()`, and a NUL simply ends the output.
fn decode_ansi_c(
    seg: &[u8],
    start: usize,
    stop_at_quote: bool,
    w: &mut [u8; PATH_MAX],
    q: &mut [bool; PATH_MAX],
    wlen: &mut usize,
) -> usize {
    let len = seg.len();
    let mut k = start;
    while k < len {
        let c = seg[k];
        if c == b'\'' && stop_at_quote {
            return k + 1;
        }
        if c != b'\\' || k + 1 >= len {
            push_char(w, q, wlen, c, true);
            k += 1;
            continue;
        }
        let e = seg[k + 1];
        let simple = match e {
            b'a' => 0x07u8,
            b'b' => 0x08,
            b'e' | b'E' => 0x1b,
            b'f' => 0x0c,
            b'n' => 0x0a,
            b'r' => 0x0d,
            b't' => 0x09,
            b'v' => 0x0b,
            b'\\' => b'\\',
            b'\'' => b'\'',
            b'"' => b'"',
            b'?' => b'?',
            _ => 0,
        };
        if simple != 0 {
            push_char(w, q, wlen, simple, true);
            k += 2;
            continue;
        }
        if e >= b'0' && e <= b'7' {
            /* Up to three octal digits; bash masks the value to one byte
             * (`$'\777'` is 0xFF, `$'\0101'` is 0x08 then `1`). */
            let mut v = 0u32;
            let mut d = 0usize;
            while d < 3 && k + 1 + d < len && seg[k + 1 + d] >= b'0' && seg[k + 1 + d] <= b'7' {
                v = (v << 3) | (seg[k + 1 + d] - b'0') as u32;
                d += 1;
            }
            let b = (v & 0xff) as u8;
            k += 1 + d;
            if b == 0 {
                return if stop_at_quote { skip_to_ansi_c_end(seg, k) } else { len };
            }
            push_char(w, q, wlen, b, true);
            continue;
        }
        if e == b'x' || e == b'u' || e == b'U' {
            let maxd = if e == b'x' { 2 } else if e == b'u' { 4 } else { 8 };
            let mut v = 0u32;
            let mut d = 0usize;
            while d < maxd && k + 2 + d < len {
                let h = seg[k + 2 + d];
                let hv = match h {
                    b'0'..=b'9' => (h - b'0') as u32,
                    b'a'..=b'f' => (h - b'a' + 10) as u32,
                    b'A'..=b'F' => (h - b'A' + 10) as u32,
                    _ => break,
                };
                v = v.wrapping_mul(16).wrapping_add(hv);
                d += 1;
            }
            if d == 0 {
                /* `\x` with no hex digits is literal, backslash included. */
                push_char(w, q, wlen, b'\\', true);
                push_char(w, q, wlen, e, true);
                k += 2;
                continue;
            }
            k += 2 + d;
            if e == b'x' {
                let b = (v & 0xff) as u8;
                if b == 0 {
                    return if stop_at_quote { skip_to_ansi_c_end(seg, k) } else { len };
                }
                push_char(w, q, wlen, b, true);
            } else {
                if v == 0 {
                    return if stop_at_quote { skip_to_ansi_c_end(seg, k) } else { len };
                }
                push_utf8_cp(w, q, wlen, v, true);
            }
            continue;
        }
        if e == b'c' {
            if k + 2 >= len || (stop_at_quote && seg[k + 2] == b'\'') {
                /* `\c` at the end of the string is literal (the `'` that
                 * follows is the closing quote, not a control target: using
                 * it as `'` & 0x1f ate the quote and swallowed the rest of
                 * the line, so `$'\c'` printed BEL instead of `\c`). In a
                 * `${name@E}` value there is no closing quote, so `\c'`
                 * there really is the control escape for `'` (0x07). */
                push_char(w, q, wlen, b'\\', true);
                push_char(w, q, wlen, b'c', true);
                k += 2;
                continue;
            }
            let x = seg[k + 2];
            /* bash takes the byte after `\c` as the control target; when that
             * byte is a backslash it eats an escaped `\\` as one character
             * (`$'\c\\A'` is 0x1c then `A`; `$'\c\n'` is 0x1c then `n`). */
            let esc_pair = x == b'\\' && k + 3 < len && seg[k + 3] == b'\\';
            let r = if x == b'?' { 0x7fu8 } else { x & 0x1f };
            k += if esc_pair { 4 } else { 3 };
            if r == 0 {
                return if stop_at_quote { skip_to_ansi_c_end(seg, k) } else { len };
            }
            push_char(w, q, wlen, r, true);
            continue;
        }
        /* Unknown escape: keep the backslash and the letter. */
        push_char(w, q, wlen, b'\\', true);
        push_char(w, q, wlen, e, true);
        k += 2;
    }
    len
}

/// Index just past the closing `'` of the `$'...'` unit whose body is being
/// scanned at `k`, used after a NUL byte truncated the unit's output.
fn skip_to_ansi_c_end(seg: &[u8], mut k: usize) -> usize {
    let len = seg.len();
    while k < len {
        if seg[k] == b'\\' {
            k += 2;
            continue;
        }
        if seg[k] == b'\'' {
            return k + 1;
        }
        k += 1;
    }
    len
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
    q: &mut [bool; PATH_MAX],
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
            /* `~` and `~/...` at the head of an unquoted word expand to
             * $HOME, as in every POSIX shell: `echo ~` used to print a literal
             * tilde and `echo ~/notes` the literal path. `~name` names another
             * user's home and there is no user table to ask, so it stays
             * literal (same rule as `Shell::abs_path`). Redirection targets are
             * left alone: `abs_path` expands the tilde on them when opening.
             * The bytes coming from HOME are unquoted so `~/x*` still globs. */
            if *wlen > 0
                && w[0] == b'~'
                && !q[0]
                && (*wlen == 1 || (w[1] == b'/' && !q[1]))
            {
                if let Some(home) = shell.get_var(b"HOME") {
                    let mut nw = [0u8; PATH_MAX];
                    let mut nq = [false; PATH_MAX];
                    let mut n = 0usize;
                    let mut home_slash = false;
                    for &b in home.iter() {
                        if n < PATH_MAX {
                            nw[n] = b;
                            nq[n] = false;
                            n += 1;
                            home_slash = b == b'/';
                        }
                    }
                    /* `~/x` with HOME=/ must not come out as `//x`. */
                    let mut k = if home_slash { 2 } else { 1 };
                    while k < *wlen && n < PATH_MAX {
                        nw[n] = w[k];
                        nq[n] = q[k];
                        n += 1;
                        k += 1;
                    }
                    for k in 0..n {
                        w[k] = nw[k];
                        q[k] = nq[k];
                    }
                    *wlen = n;
                }
            }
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
                1 | 4 => *in_off = Some(o),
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
        /* An empty redirection target is still a target: `> ""` or `> $unset`
         * used to clear redir_mode and silently run the command with stdout
         * unchanged, creating no file and reporting success. Record the empty
         * path so the statement runner refuses it like any other bad target. */
        if *redir_mode != 0 {
            let o = push_bytes(scratch, spos, b"");
            match *redir_mode {
                1 | 4 => *in_off = Some(o),
                2 | 3 => {
                    *out_off = Some(o);
                    *append_flag = *redir_mode == 3;
                }
                _ => {}
            }
        } else if *saw_quote && *argc < MAX_ARGS {
            /* `echo a "" b` must keep the middle field: an empty word that came
             * from quotes is still an argument, and dropping it silently shifted
             * every following argument one slot left. */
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
    let mut dq_prev_quote = false;
    let mut spos = 0usize;
    let mut redir_mode = 0u8;
    let mut too_long = false;
    let mut bad_fd = false;
    let mut saw_heredoc = false;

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
            } else if c == b'$' && redir_mode == 0
                && (quoted_at_len(seg, i) > 0 || quoted_at_slice_len(seg, i) > 0)
            {
                /* `"$@"` / `"${@}"` and the positional slice `"${@:off[:len]}"`
                 * each produce one word per selected parameter, not one
                 * space-joined word: `set -- a 'b c'; printf '<%s>' "$@"`
                 * printed `<a b c>` (one argument) while every POSIX shell
                 * passes `<a><b c>`. The parameters go between the prefix
                 * already in `w` and whatever follows the quote: `pre"$@"post`
                 * is `pre`+`$1`, `$2`..., last+`post`. With no parameters the
                 * expansion adds no word at all (`"$@"` alone vanishes,
                 * `pre"$@"post` stays one word). A redirection target keeps
                 * the joined form below. */
                let atlen = quoted_at_len(seg, i);
                let slen = if atlen == 0 { quoted_at_slice_len(seg, i) } else { 0 };
                /* A leading assignment (`x="$@"`) is one field whatever the
                 * parameter count: bash joins `"$@"` with spaces there
                 * (`x=pre"$@"post` is `prea b cpost`), while the same text as
                 * an argument of a command (`printf x="$@"`) does split.
                 * Only an assignment-shaped current word after nothing but
                 * earlier assignments is the assignment form. */
                let mut assignment_form =
                    super::cmds::split_assignment(&w[..wlen]).is_some();
                if assignment_form {
                    for k in 0..argc {
                        if super::cmds::split_assignment(&scratch[offs[k].0..offs[k].1])
                            .is_none()
                        {
                            assignment_form = false;
                            break;
                        }
                    }
                }
                if assignment_form {
                    i = expand_var(shell, seg, i, &mut w, &mut q, &mut wlen, true);
                    in_word = true;
                    continue;
                }
                if slen > 0 {
                    let close = i + slen - 1;
                    let body = &seg[i + 4..close];
                    match eval_pos_slice(shell, body) {
                        Ok((start, end)) => {
                            if start >= end {
                                if wlen == 0 && !dq_prev_quote {
                                    saw_quote = false;
                                }
                            } else {
                                let mut idx = start;
                                while idx < end {
                                    let item: &[u8] = if idx == 0 {
                                        b"nsh"
                                    } else {
                                        shell.positional(idx as usize).unwrap_or(b"")
                                    };
                                    for &b in item {
                                        push_char(&mut w, &mut q, &mut wlen, b, true);
                                    }
                                    saw_quote = true;
                                    if idx + 1 < end {
                                        finish_word(
                                            &mut w, &mut wlen, &mut q, &mut saw_quote,
                                            &mut redir_mode, shell, scratch, &mut spos,
                                            &mut offs, &mut argc, &mut in_off, &mut out_off,
                                            &mut append_flag, &mut too_long,
                                        );
                                    }
                                    idx += 1;
                                }
                                in_word = true;
                            }
                        }
                        Err(e) => {
                            if !shell.has_xerr() {
                                shell.set_arith_err(e);
                            }
                        }
                    }
                    i += slen;
                    continue;
                }
                let n = shell.positional_count();
                if n == 0 {
                    if wlen == 0 && !dq_prev_quote {
                        saw_quote = false;
                    }
                    i += atlen;
                    continue;
                }
                let mut idx = 1usize;
                while idx <= n {
                    if let Some(v) = shell.positional(idx) {
                        for &b in v.iter() {
                            push_char(&mut w, &mut q, &mut wlen, b, true);
                        }
                    }
                    saw_quote = true;
                    if idx < n {
                        /* Ends this field; an empty parameter still becomes
                         * an empty argument (printf '<%s>' sees it). */
                        finish_word(
                            &mut w, &mut wlen, &mut q, &mut saw_quote, &mut redir_mode,
                            shell, scratch, &mut spos, &mut offs, &mut argc, &mut in_off,
                            &mut out_off, &mut append_flag, &mut too_long,
                        );
                    }
                    idx += 1;
                }
                in_word = true;
                i += atlen;
                continue;
            } else if c == b'$' && redir_mode == 0
                && quoted_at_op_list_len(seg, i) > 0
                && !is_assignment_context(&w[..wlen], scratch, &offs, argc)
            {
                /* `"${@@op}"` transforms each positional parameter and
                 * produces one word per parameter (bash: `set -- 'a b' c;
                 * printf '<%s>' "${@@U}"` -> `<A B><C>`). The joined form
                 * expand_var() builds stays right for `"${*@op}"`, an
                 * assignment value (`x="${@@U}"` is `A B C`) and a
                 * redirection target. `"${@@A}"` instead spills the tokens
                 * of `set -- 'p1' 'p2'` into separate words, and `"${@@a}"`
                 * yields one empty word per parameter. */
                let qatop = quoted_at_op_list_len(seg, i);
                let op = seg[i + 4];
                let n = shell.positional_count();
                if n == 0 {
                    if wlen == 0 && !dq_prev_quote {
                        saw_quote = false;
                    }
                    i += qatop;
                    continue;
                }
                let mut idx = 1usize;
                while idx <= n {
                    if op == b'A' {
                        if idx == 1 {
                            for &b in b"set" {
                                push_char(&mut w, &mut q, &mut wlen, b, true);
                            }
                            saw_quote = true;
                            finish_word(
                                &mut w, &mut wlen, &mut q, &mut saw_quote, &mut redir_mode,
                                shell, scratch, &mut spos, &mut offs, &mut argc, &mut in_off,
                                &mut out_off, &mut append_flag, &mut too_long,
                            );
                            for &b in b"--" {
                                push_char(&mut w, &mut q, &mut wlen, b, true);
                            }
                            saw_quote = true;
                            finish_word(
                                &mut w, &mut wlen, &mut q, &mut saw_quote, &mut redir_mode,
                                shell, scratch, &mut spos, &mut offs, &mut argc, &mut in_off,
                                &mut out_off, &mut append_flag, &mut too_long,
                            );
                        }
                        if let Some(v) = shell.positional(idx) {
                            push_a_quoted(v, &mut w, &mut q, &mut wlen);
                        }
                    } else if let Some(v) = shell.positional(idx) {
                        push_at_op(shell, op, b"", v, &mut w, &mut q, &mut wlen);
                    }
                    saw_quote = true;
                    if idx < n {
                        finish_word(
                            &mut w, &mut wlen, &mut q, &mut saw_quote, &mut redir_mode,
                            shell, scratch, &mut spos, &mut offs, &mut argc, &mut in_off,
                            &mut out_off, &mut append_flag, &mut too_long,
                        );
                    }
                    idx += 1;
                }
                in_word = true;
                i += qatop;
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
                    &mut w, &mut wlen, &mut q, &mut saw_quote, &mut redir_mode, shell, scratch,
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
            dq_prev_quote = saw_quote;
            saw_quote = true;
            in_word = true;
            i += 1;
            continue;
        }
        if c == b'$' {
            if i + 1 < len && seg[i + 1] == b'\'' {
                /* `$'...'` ANSI-C quoting (bash extension): decode escapes
                 * and treat the result as a quoted word, so `*`/`?` in it
                 * never glob and `;`/`|`/`#` inside never split. */
                i = push_ansi_c(seg, i, &mut w, &mut q, &mut wlen);
                saw_quote = true;
                in_word = true;
                continue;
            }
            if i + 1 < len && seg[i + 1] == b'"' {
                /* `$"..."` locale translation string: in this single-locale
                 * shell it is the same as `"..."` with the `$` dropped. */
                in_double = true;
                saw_quote = true;
                in_word = true;
                i += 2;
                continue;
            }
            if i + 1 < len && seg[i + 1] == b'(' {
                finish_subst(shell, seg, &mut i, &mut w, &mut q, &mut wlen, false);
                in_word = true;
                continue;
            }
            /* Unquoted `$@`/`$*`, `${@}`/`${*}`, `${@:off[:len]}`/
             * `${*:off[:len]}`: every selected parameter is field-split at
             * `$IFS` (with the prefix glued to the first field and the suffix
             * to the last), as in bash. `$*` differs from `$@` only inside
             * double quotes; unquoted it splits the same way. An assignment
             * value is the exception: `x=$@` and `x=$*` join the values. */
            let uatlen = unquoted_at_len(seg, i);
            let uslen = if uatlen == 0 { unquoted_at_slice_len(seg, i) } else { 0 };
            if redir_mode == 0 && (uatlen > 0 || uslen > 0) {
                if !is_assignment_context(&w[..wlen], scratch, &offs, argc) {
                    if uslen > 0 {
                        let close = i + uslen - 1;
                        let body = &seg[i + 4..close];
                        match eval_pos_slice(shell, body) {
                            Ok((start, end)) if start < end => {
                                push_unquoted_pos_range(
                                    shell, start as usize, end as usize, &mut w, &mut q,
                                    &mut wlen, &mut saw_quote, &mut redir_mode, scratch,
                                    &mut spos, &mut offs, &mut argc, &mut in_off, &mut out_off,
                                    &mut append_flag, &mut too_long,
                                );
                            }
                            Ok(_) => {}
                            Err(e) => {
                                if !shell.has_xerr() {
                                    shell.set_arith_err(e);
                                }
                            }
                        }
                        i += uslen;
                        in_word = true;
                        continue;
                    }
                    let n = shell.positional_count();
                    push_unquoted_pos_range(
                        shell, 1, n + 1, &mut w, &mut q, &mut wlen, &mut saw_quote,
                        &mut redir_mode, scratch, &mut spos, &mut offs, &mut argc,
                        &mut in_off, &mut out_off, &mut append_flag, &mut too_long,
                    );
                    i += uatlen;
                    in_word = true;
                    continue;
                }
            }
            /* Unquoted variable expansion (`$NAME`, `${NAME}`, `${NAME:-x}`,
             * `$1`, ...): the result is field-split at `$IFS` exactly like
             * the positional forms above, so `v='a b'; printf '<%s>' $v`
             * passes two arguments (with an existing prefix glued to the
             * first field and the text after the expansion to the last).
             * Assignment values and redirection targets are not split. */
            let plain = redir_mode == 0
                && !is_assignment_context(&w[..wlen], scratch, &offs, argc);
            if !plain {
                i = expand_var(shell, seg, i, &mut w, &mut q, &mut wlen, false);
            } else {
                let mut tw = [0u8; PATH_MAX];
                let mut tq = [false; PATH_MAX];
                let mut twlen = 0usize;
                let next = expand_var(shell, seg, i, &mut tw, &mut tq, &mut twlen, false);
                if twlen > 0 {
                    let mut val = [0u8; PATH_MAX];
                    let mut vq = [false; PATH_MAX];
                    let n = twlen.min(PATH_MAX);
                    val[..n].copy_from_slice(&tw[..n]);
                    vq[..n].copy_from_slice(&tq[..n]);
                    push_unquoted_split_value(
                        shell, &val[..n], &vq[..n], &mut w, &mut q, &mut wlen, &mut saw_quote,
                        &mut redir_mode, scratch, &mut spos, &mut offs, &mut argc,
                        &mut in_off, &mut out_off, &mut append_flag, &mut too_long,
                    );
                }
                i = next;
            }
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
            /* `0<file`: a lone unquoted digit directly in front of the
             * operator is an fd prefix, not an operand. Before this
             * `wc -l 0</c.txt` tried to open a file named "0" and
             * `echo hi 1>/o` wrote "hi 1" into /o. nsh has stdin (0) and one
             * merged output stream (1); any other fd is flagged and refused
             * by the caller instead of being passed on as an argument. */
            if in_word && !saw_quote && wlen == 1 && w[0].is_ascii_digit() {
                if w[0] != b'0' {
                    bad_fd = true;
                }
                for b in w.iter_mut() {
                    *b = 0;
                }
                wlen = 0;
                in_word = false;
            } else if in_word {
                finish_word(
                    &mut w, &mut wlen, &mut q, &mut saw_quote, &mut redir_mode, shell, scratch,
                    &mut spos, &mut offs, &mut argc, &mut in_off, &mut out_off, &mut append_flag, &mut too_long,
                );
                /* finish_word emptied the word buffer, so the next
                 * whitespace must not run it again: the empty-word path in
                 * finish_word clears redir_mode, which silently turned
                 * "cmd < file" into "cmd file" with no input redirection. */
                in_word = false;
            }
            if i + 1 < len && seg[i + 1] == b'<' {
                /* `<<DELIM` heredoc: the next word is the delimiter, not a
                 * path. The body is collected by the line reader
                 * (Shell::collect_heredoc) before the statement runs. */
                redir_mode = 4;
                saw_heredoc = true;
                i += 2;
                if i < len && seg[i] == b'-' {
                    i += 1; /* <<- */
                }
                continue;
            }
            redir_mode = 1;
            i += 1;
            continue;
        }
        if c == b'>' {
            let mut fd = 1u8;
            if in_word && !saw_quote && wlen == 1 && w[0].is_ascii_digit() {
                fd = w[0] - b'0';
                for b in w.iter_mut() {
                    *b = 0;
                }
                wlen = 0;
                in_word = false;
            } else if in_word {
                finish_word(
                    &mut w, &mut wlen, &mut q, &mut saw_quote, &mut redir_mode, shell, scratch,
                    &mut spos, &mut offs, &mut argc, &mut in_off, &mut out_off, &mut append_flag, &mut too_long,
                );
            }
            /* Same as '<': drop in_word so the space after ">" cannot
             * re-enter finish_word with an empty buffer and wipe the
             * pending redirect ("echo hi > /a" used to print "hi /a"). */
            in_word = false;
            if i + 1 < len && seg[i + 1] == b'&' {
                /* `N>&M` and `>&-` duplicate or close a descriptor. stdout and
                 * stderr already share one sink in nsh, so the copy is a no-op
                 * - but it has to be consumed here, otherwise the `&` reached
                 * the background-job check and `cmd >f 2>&1` failed with
                 * "background jobs ('&') are not supported". `>&file` with no
                 * descriptor number is "both streams to file", which for one
                 * merged stream is an ordinary output redirect. */
                let j = i + 2;
                if j < len && (seg[j] == b'-' || seg[j].is_ascii_digit()) {
                    i = j;
                    while i < len && (seg[i] == b'-' || seg[i].is_ascii_digit()) {
                        i += 1;
                    }
                    continue;
                }
                if fd != 1 {
                    bad_fd = true;
                }
                redir_mode = 2;
                i += 2;
                continue;
            }
            if fd != 1 {
                bad_fd = true;
            }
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
            &mut w, &mut wlen, &mut q, &mut saw_quote, &mut redir_mode, shell, scratch, &mut spos,
            &mut offs, &mut argc, &mut in_off, &mut out_off, &mut append_flag, &mut too_long,
        );
    }

    for k in 0..argc {
        cmd.argv[k] = &scratch[offs[k].0..offs[k].1];
    }
    cmd.too_long = too_long;
    cmd.bad_fd = bad_fd;
    cmd.argc = argc;
    if let Some(o) = in_off {
        cmd.redir_in = Some(&scratch[o.0..o.1]);
    }
    if let Some(o) = out_off {
        cmd.redir_out = Some(&scratch[o.0..o.1]);
        cmd.append = append_flag;
    }
    cmd.heredoc = saw_heredoc;
    cmd
}

/// Run `$(...)` starting at a `$` that precedes `(`; advances `i` past the
/// closing `)`. The result is appended to `w`.
///
/// The matching bracket comes from `scan::skip_subst`, the same matcher the
/// line splitter uses. This function used to count every `)` it saw, so a `)`
/// inside a quoted argument or escaped as `\)` closed the substitution early:
/// `echo $(printf '%s' 'a)b')` ran `printf %s 'a` and left the tail `b')` as
/// an argument of `echo`.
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
    /* `$(( expression ))` is integer arithmetic, not a command substitution
     * of a subshell: in bash `$((` always opens an arithmetic expansion.
     * `skip_subst` already balances the parentheses (the first `(` opens the
     * substitution, the second is the first bracket of the expression), so
     * the expansion closes at the same `)` it returns and the byte before it
     * is the second closing parenthesis. Before this, `$((1+2))` ran a
     * command named `(1+2)` and `$((a>b))` even created a file named `b)`.
     * A failed evaluation is recorded on the shell; the statement runner
     * refuses the command with status 1 (see `Shell::take_arith_err`). */
    if start + 2 < seg.len() && seg[start + 2] == b'(' {
        if let Some(j) = scan::skip_subst(seg, start) {
            if j > start + 2 && seg[j - 1] == b')' {
                let inner = &seg[start + 3..j - 1];
                match super::arith::eval(shell, inner) {
                    Ok(v) => push_i64(w, q, wlen, v, quoted),
                    Err(e) => {
                        if !shell.has_xerr() {
                            shell.set_arith_err(e);
                        }
                    }
                }
                *i = j + 1;
                return;
            }
        }
    }
    if let Some(j) = scan::skip_subst(seg, start) {
        let inner = &seg[start + 2..j];
        let mut cap = Capture::new();
        let r = shell.run_subst(inner, &mut cap);
        shell.last_subst = r;
        let mut dlen = cap.len;
        /* POSIX command substitution strips every trailing newline, not just
         * one: `x=$(printf 'a\n\n')` yields `a`, and a substitution whose
         * output is only newlines yields the empty string. Stripping a single
         * one left an extra `\n` on the value and broke multi-line captures
         * from tools that terminate each line with `\n` plus a final blank. */
        while dlen > 0 && cap.buf[dlen - 1] == b'\n' {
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

/// Length of the double-quote-only positional splices `$@` (2) and `${@}`
/// (4) starting at `i`; 0 when this `$` is anything else. `"$*"` and
/// `"${*}"` are deliberately absent: those join with the first byte of IFS
/// into a single word, which `expand_var()` already does.
fn quoted_at_len(seg: &[u8], i: usize) -> usize {
    if i + 1 < seg.len() && seg[i] == b'$' && seg[i + 1] == b'@' {
        return 2;
    }
    if i + 3 < seg.len()
        && seg[i] == b'$'
        && seg[i + 1] == b'{'
        && seg[i + 2] == b'@'
        && seg[i + 3] == b'}'
    {
        return 4;
    }
    0
}

/// Length of a quoted positional transform list `"${@@op}"` (6) for the
/// supported `@` operators; 0 otherwise. `"${*@op}"` is deliberately absent:
/// it joins into one word (bash keeps `"${*@U}"` as `A B C D`), whereas
/// `"${@@U}"` yields one word per positional parameter.
fn quoted_at_op_list_len(seg: &[u8], i: usize) -> usize {
    if i + 5 < seg.len()
        && seg[i] == b'$'
        && seg[i + 1] == b'{'
        && seg[i + 2] == b'@'
        && seg[i + 3] == b'@'
        && matches!(seg[i + 4], b'Q' | b'K' | b'U' | b'u' | b'L' | b'E' | b'A' | b'a' | b'P')
        && seg[i + 5] == b'}'
    {
        return 6;
    }
    0
}

fn quoted_at_slice_len(seg: &[u8], i: usize) -> usize {
    if i + 4 < seg.len()
        && seg[i] == b'$'
        && seg[i + 1] == b'{'
        && seg[i + 2] == b'@'
        && seg[i + 3] == b':'
    {
        if let Some(close) = find_brace_close(seg, i + 2) {
            return close + 1 - i;
        }
    }
    0
}

/// The same two spellings for `*` (`$*`, `${*}`). Quoted they join into one
/// word with the first byte of `$IFS`; unquoted they split into fields just
/// like `$@`, so the unquoted branch needs to see them too.
fn unquoted_at_len(seg: &[u8], i: usize) -> usize {
    if i + 1 < seg.len() && seg[i] == b'$' && (seg[i + 1] == b'@' || seg[i + 1] == b'*') {
        return 2;
    }
    if i + 3 < seg.len()
        && seg[i] == b'$'
        && seg[i + 1] == b'{'
        && (seg[i + 2] == b'@' || seg[i + 2] == b'*')
        && seg[i + 3] == b'}'
    {
        return 4;
    }
    0
}

fn unquoted_at_slice_len(seg: &[u8], i: usize) -> usize {
    if i + 4 < seg.len()
        && seg[i] == b'$'
        && seg[i + 1] == b'{'
        && (seg[i + 2] == b'@' || seg[i + 2] == b'*')
        && seg[i + 3] == b':'
    {
        if let Some(close) = find_brace_close(seg, i + 2) {
            return close + 1 - i;
        }
    }
    0
}

/// Whether `IFS` makes byte `b` a field delimiter, and if so whether it is
/// IFS whitespace (space/tab/newline) or a non-whitespace delimiter.
fn ifs_delim_kind(shell: &Shell, b: u8) -> u8 {
    let is = match shell.get_var(b"IFS") {
        Some(ifs) => ifs.contains(&b),
        None => b == b' ' || b == b'\t' || b == b'\n',
    };
    if !is {
        0
    } else if b == b' ' || b == b'\t' || b == b'\n' {
        1
    } else {
        2
    }
}

/// Whether the word being built (and every completed argument before it)
/// is an assignment of the form NAME=value. Assignments are not field-split
/// in POSIX shells: `x=$v` keeps spaces in one value.
fn is_assignment_context(
    w: &[u8],
    scratch: &[u8],
    offs: &[(usize, usize)],
    argc: usize,
) -> bool {
    if super::cmds::split_assignment(w).is_none() {
        return false;
    }
    for k in 0..argc {
        if super::cmds::split_assignment(&scratch[offs[k].0..offs[k].1]).is_none() {
            return false;
        }
    }
    true
}

/// Unquoted scalar expansion (`$NAME`, `${NAME}`, `$1`, ...) field-split at
/// `$IFS`; text already in `w` stays glued to the first field and the final
/// field is left in `w` so whatever follows the expansion joins it.
#[allow(clippy::too_many_arguments)]
fn push_unquoted_split_value(
    shell: &mut Shell,
    value: &[u8],
    value_q: &[bool],
    w: &mut [u8; PATH_MAX],
    q: &mut [bool; PATH_MAX],
    wlen: &mut usize,
    saw_quote: &mut bool,
    redir_mode: &mut u8,
    scratch: &mut [u8],
    spos: &mut usize,
    offs: &mut [(usize, usize); MAX_ARGS],
    argc: &mut usize,
    in_off: &mut Option<(usize, usize)>,
    out_off: &mut Option<(usize, usize)>,
    append_flag: &mut bool,
    too_long: &mut bool,
) {
    let mut cur_has = *wlen > 0;
    for (k, &b) in value.iter().enumerate() {
        /* Bytes that came out of a quoted piece of the expansion (for
         * example `$'a\tb'` or `"a b"` inside `${x:-...}`) are not IFS
         * delimiters and keep their quotes, exactly as bash does. */
        if value_q.get(k).copied().unwrap_or(false) {
            push_char(w, q, wlen, b, true);
            cur_has = true;
            continue;
        }
        match ifs_delim_kind(shell, b) {
            0 => {
                push_char(w, q, wlen, b, false);
                cur_has = true;
            }
            1 => {
                if cur_has {
                    finish_word(w, wlen, q, saw_quote, redir_mode, shell, scratch, spos,
                                offs, argc, in_off, out_off, append_flag, too_long);
                    cur_has = false;
                }
            }
            _ => {
                /* Non-whitespace IFS byte ends a field even when empty. */
                if !cur_has {
                    *saw_quote = true;
                }
                finish_word(w, wlen, q, saw_quote, redir_mode, shell, scratch, spos,
                            offs, argc, in_off, out_off, append_flag, too_long);
                cur_has = false;
            }
        }
    }
}

/// Unquoted `$@` / `${@}` / `${@:off[:len]}`: split each selected positional
/// parameter into fields at `$IFS` and finish all but the last right away so
/// the text after the expansion stays attached to the final field.
#[allow(clippy::too_many_arguments)]
fn push_unquoted_pos_range(
    shell: &mut Shell,
    start: usize,
    end: usize,
    w: &mut [u8; PATH_MAX],
    q: &mut [bool; PATH_MAX],
    wlen: &mut usize,
    saw_quote: &mut bool,
    redir_mode: &mut u8,
    scratch: &mut [u8],
    spos: &mut usize,
    offs: &mut [(usize, usize); MAX_ARGS],
    argc: &mut usize,
    in_off: &mut Option<(usize, usize)>,
    out_off: &mut Option<(usize, usize)>,
    append_flag: &mut bool,
    too_long: &mut bool,
) {
    if start >= end {
        return;
    }
    let mut made = 0usize;
    let mut idx = start;
    while idx < end {
        if idx > start && (*wlen > 0 || *saw_quote) {
            finish_word(w, wlen, q, saw_quote, redir_mode, shell, scratch, spos, offs, argc,
                        in_off, out_off, append_flag, too_long);
        }
        let mut item_buf = [0u8; PATH_MAX];
        let mut item_len = 0usize;
        {
            let item: &[u8] = if idx == 0 {
                b"nsh"
            } else {
                shell.positional(idx).unwrap_or(b"")
            };
            item_len = item.len().min(PATH_MAX);
            item_buf[..item_len].copy_from_slice(&item[..item_len]);
        }
        let item = &item_buf[..item_len];
        let mut cur_has = *wlen > 0;
        for &b in item {
            match ifs_delim_kind(shell, b) {
                0 => {
                    push_char(w, q, wlen, b, false);
                    cur_has = true;
                }
                1 => {
                    if cur_has {
                        finish_word(w, wlen, q, saw_quote, redir_mode, shell, scratch, spos,
                                    offs, argc, in_off, out_off, append_flag, too_long);
                        made += 1;
                        cur_has = false;
                    }
                }
                _ => {
                    /* A non-whitespace IFS byte ends a field even when it is
                     * empty (`IFS=:; set -- :` still yields one empty arg). */
                    if !cur_has {
                        *saw_quote = true;
                    }
                    finish_word(w, wlen, q, saw_quote, redir_mode, shell, scratch, spos,
                                offs, argc, in_off, out_off, append_flag, too_long);
                    made += 1;
                    cur_has = false;
                }
            }
        }
        if cur_has {
            made += 1;
        }
        idx += 1;
    }
    /* All selected parameters were empty/whitespace: a prefix already in the
     * word is still its own field, so text after `$@` starts a new one. */
    if made == 0 && (*wlen > 0 || *saw_quote) {
        finish_word(w, wlen, q, saw_quote, redir_mode, shell, scratch, spos, offs, argc,
                    in_off, out_off, append_flag, too_long);
    }
}

/// Separator used between positional parameters for `$*` and its braced
/// slice `${*:off[:len]}`: an unset `$IFS` means one space, an empty one
/// joins with nothing, and otherwise the first character (not byte) of
/// `$IFS` is copied into `sep`.
fn ifs_star_sep(shell: &Shell) -> ([u8; 4], usize) {
    let mut sep = [b' '; 4];
    let mut sep_len = 1usize;
    if let Some(ifs) = shell.get_var(b"IFS") {
        if ifs.is_empty() {
            sep_len = 0;
        } else {
            let cl = char_len(ifs[0]).min(ifs.len());
            sep[..cl].copy_from_slice(&ifs[..cl]);
            sep_len = cl;
        }
    }
    (sep, sep_len)
}

/// Append every positional parameter, joined by spaces (`$@`) or, for `$*`
/// (`star`), by the first character of `$IFS` (`IFS=:; set -- a b` makes
/// `$*` read `a:b`; an empty `$IFS` joins with nothing, an unset one with a
/// space, as in bash).
fn push_positional_all(
    shell: &Shell,
    w: &mut [u8; PATH_MAX],
    q: &mut [bool; PATH_MAX],
    wlen: &mut usize,
    quoted: bool,
    star: bool,
) {
    let n = shell.positional_count();
    let (sep, sep_len) = if star {
        ifs_star_sep(shell)
    } else {
        ([b' '; 4], 1usize)
    };
    for idx in 1..=n {
        if idx > 1 {
            for &b in &sep[..sep_len] {
                push_char(w, q, wlen, b, quoted);
            }
        }
        if let Some(v) = shell.positional(idx) {
            for &b in v.iter() {
                push_char(w, q, wlen, b, quoted);
            }
        }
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
    /* `$[expr]`, the old spelling of `$((expr))` that bash still accepts.
     * It used to be printed literally (`echo $[1+2]` printed `$[1+2]`), so
     * scripts written in the pre-`$(())` style did arithmetic on text. */
    if j < len && seg[j] == b'[' {
        let mut e = j + 1;
        while e < len && seg[e] != b']' {
            e += 1;
        }
        if e < len {
            match super::arith::eval(shell, &seg[j + 1..e]) {
                Ok(v) => push_i64(w, q, wlen, v, quoted),
                Err(err) => {
                    if !shell.has_xerr() {
                        shell.set_arith_err(err);
                    }
                }
            }
            return e + 1;
        }
    }
    /* Special and positional parameters. Before this `$#`, `$@` and `$*`
     * came out literally and `$1`..`$9` looked up a variable whose name was a
     * digit, so `set -- a b` / `echo $#` could not work at all. `$@` and `$*`
     * are joined with single spaces: nsh does not field-split the result of
     * an expansion, so for `echo` the text is the same as bash's. */
    if j < len {
        match seg[j] {
            b'#' => {
                push_int(w, q, wlen, shell.positional_count() as i32, quoted);
                return j + 1;
            }
            b'@' | b'*' => {
                push_positional_all(shell, w, q, wlen, quoted, seg[j] == b'*');
                return j + 1;
            }
            b'0' => {
                for &b in b"nsh" {
                    push_char(w, q, wlen, b, quoted);
                }
                return j + 1;
            }
            b'$' => {
                /* `$$` is the shell's own process id (not the subshell's,
                 * matching bash, where `$$` inside `$(...)` is still the
                 * parent shell's pid). */
                push_i64(w, q, wlen, crate::sys::getpid() as i64, quoted);
                return j + 1;
            }
            b'1'..=b'9' => {
                let idx = (seg[j] - b'0') as usize;
                if let Some(v) = shell.positional(idx) {
                    for &b in v.iter() {
                        push_char(w, q, wlen, b, quoted);
                    }
                } else if shell.opt_u {
                    let name = [b'$', seg[j]];
                    shell.raise_xerr(&name, b"unbound variable");
                }
                return j + 1;
            }
            _ => {}
        }
    }
    /* `${NAME}` and `${?}`: the braced form is the only way to put a
     * variable next to a name byte (`${HOME}x` is not `$HOMEx`) and the
     * usual spelling in scripts. Before this the braces were printed
     * literally: `echo ${HOME}/x` printed `${HOME}/x`. A `${` that is not
     * closed by a `}` after a valid name stays literal, byte for byte. */
    if j < len && seg[j] == b'{' {
        let ns = j + 1;
        if ns + 1 < len && seg[ns] == b'?' && seg[ns + 1] == b'}' {
            push_int(w, q, wlen, shell.last, quoted);
            return ns + 2;
        }
        if ns + 1 < len && seg[ns] == b'#' && seg[ns + 1] == b'}' {
            push_int(w, q, wlen, shell.positional_count() as i32, quoted);
            return ns + 2;
        }
        if ns + 1 < len && seg[ns] == b'$' && seg[ns + 1] == b'}' {
            push_i64(w, q, wlen, crate::sys::getpid() as i64, quoted);
            return ns + 2;
        }
        /* `${#@}` / `${#*}`: number of positional parameters, the same
         * value as `$#`. These used to fall through to the literal text. */
        if ns + 2 < len
            && seg[ns] == b'#'
            && (seg[ns + 1] == b'@' || seg[ns + 1] == b'*')
            && seg[ns + 2] == b'}'
        {
            push_int(w, q, wlen, shell.positional_count() as i32, quoted);
            return ns + 3;
        }
        /* `${#NAME}`: the length in bytes of a variable. Only the length of
         * the substituted text is ever used, so the unit is bytes. */
        if ns < len && seg[ns] == b'#' {
            let mut k = ns + 1;
            while k < len && is_var_char(seg[k]) {
                k += 1;
            }
            if k > ns + 1 && k < len && seg[k] == b'}' {
                let name = &seg[ns + 1..k];
                let mut tmp = [0u8; 64];
                let (vlen, exists) = param_value(shell, name, &mut tmp);
                if !exists && shell.opt_u {
                    shell.raise_xerr(name, b"unbound variable");
                }
                push_int(w, q, wlen, vlen as i32, quoted);
                return k + 1;
            }
        }
        if ns + 1 < len && (seg[ns] == b'@' || seg[ns] == b'*') && seg[ns + 1] == b'}' {
            push_positional_all(shell, w, q, wlen, quoted, seg[ns] == b'*');
            return ns + 2;
        }
        /* `${1}` .. `${9}` (and multi-digit forms, which simply read as
         * "not set" past POS_MAX): a braced all-digit name is a positional
         * parameter, not a variable. `${0}` is the shell name. */
        {
            let mut d = ns;
            while d < len && seg[d].is_ascii_digit() {
                d += 1;
            }
            if d > ns && d < len && seg[d] == b'}' {
                let mut idx = 0usize;
                for &b in &seg[ns..d] {
                    idx = idx.saturating_mul(10).saturating_add((b - b'0') as usize);
                    if idx > 100000 {
                        break;
                    }
                }
                if idx == 0 {
                    for &b in b"nsh" {
                        push_char(w, q, wlen, b, quoted);
                    }
                } else if let Some(v) = shell.positional(idx) {
                    for &b in v.iter() {
                        push_char(w, q, wlen, b, quoted);
                    }
                } else if shell.opt_u {
                    shell.raise_xerr(&seg[ns..d], b"unbound variable");
                }
                return d + 1;
            }
        }
        /* `${NAME:-word}`, `${NAME-word}`, `${NAME:+word}`, `${NAME+word}`,
         * `${NAME:=word}`, `${NAME=word}` and `${NAME:?word}` / `${NAME?word}`.
         * The braced operators POSIX scripts use to give a variable a default
         * were printed literally before: `echo ${NOPE:-def}` printed
         * `${NOPE:-def}` and `echo ${HOME:+set}` printed `${HOME:+set}`.
         * With a colon the test also counts an empty value as unset. `word`
         * is itself expanded (`${NOPE:-$HOME}`, `${NOPE:-${OTHER:-x}}`), and
         * `${NAME:=word}` stores the default back in the shell. `${NAME:?word}`
         * refuses the statement with the message (or the POSIX default text).
         * Positional parameters may be named as well (`${1:-x}`). */
        {
            let mut k = ns;
            while k < len && is_var_char(seg[k]) {
                k += 1;
            }
            if k > ns
                && k < len
                && (seg[k] == b':'
                    || seg[k] == b'-'
                    || seg[k] == b'+'
                    || seg[k] == b'='
                    || seg[k] == b'?')
            {
                let name = &seg[ns..k];
                let colon = seg[k] == b':';
                let opk = if colon { k + 1 } else { k };
                if opk < len && matches!(seg[opk], b'-' | b'+' | b'=' | b'?') {
                    let op = seg[opk];
                    let wstart = opk + 1;
                    if let Some(close) = find_brace_close(seg, wstart) {
                        let word = &seg[wstart..close];
                        let all_digits = !name.is_empty() && name.iter().all(|b| b.is_ascii_digit());
                        let mut cur = [0u8; 64];
                        let (cur_len, exists) = param_value(shell, name, &mut cur);
                        let set = exists && (!colon || cur_len > 0);
                        match op {
                            b'-' => {
                                if set {
                                    for &b in &cur[..cur_len] {
                                        push_char(w, q, wlen, b, quoted);
                                    }
                                } else {
                                    expand_word(shell, word, w, q, wlen, quoted);
                                }
                            }
                            b'+' => {
                                if set {
                                    expand_word(shell, word, w, q, wlen, quoted);
                                }
                            }
                            b'=' => {
                                if set {
                                    for &b in &cur[..cur_len] {
                                        push_char(w, q, wlen, b, quoted);
                                    }
                                } else {
                                    let before = *wlen;
                                    expand_word(shell, word, w, q, wlen, quoted);
                                    let end = *wlen;
                                    if !all_digits && name.len() <= 16 {
                                        shell.set_var(name, &w[before..end]);
                                    }
                                }
                            }
                            b'?' => {
                                if set {
                                    for &b in &cur[..cur_len] {
                                        push_char(w, q, wlen, b, quoted);
                                    }
                                } else {
                                    let before = *wlen;
                                    expand_word(shell, word, w, q, wlen, quoted);
                                    let end = *wlen;
                                    if end > before {
                                        shell.raise_xerr(name, &w[before..end]);
                                    } else if colon {
                                        shell.raise_xerr(name, b"parameter null or not set");
                                    } else {
                                        shell.raise_xerr(name, b"parameter not set");
                                    }
                                    *wlen = before;
                                }
                            }
                            _ => {}
                        }
                        return close + 1;
                    }
                }
            }
        }
        /* `${NAME#pat}`, `${NAME##pat}`, `${NAME%pat}`, `${NAME%%pat}`: drop
         * the shortest/longest prefix or suffix of the value that matches a
         * glob pattern. Before this every one of them printed literally, so
         * the dirname/basename/extension idioms (`${p%...}`, `${f##*.}`,
         * `${f%.*}`) did not work at all. `pat` is expanded ($VAR, $(...))
         * and may use `*`, `?` and `[...]`; quoted or backslash-escaped
         * bytes in it match literally. An empty pattern removes nothing.
         * (Keep slash-star sequences out of comments in this block: Rust
         * nests block comments, so a glob example that ends a brace with a
         * slash-star opens a second comment level and swallows the code
         * below it.) */
        {
            let mut k = ns;
            while k < len && is_var_char(seg[k]) {
                k += 1;
            }
            if k > ns && k < len && (seg[k] == b'#' || seg[k] == b'%') {
                let name = &seg[ns..k];
                let mode = seg[k];
                let mut longest = false;
                let mut wstart = k + 1;
                if wstart < len && seg[wstart] == mode {
                    longest = true;
                    wstart += 1;
                }
                if let Some(close) = find_brace_close(seg, wstart) {
                    let mut cur = [0u8; 64];
                    let (cur_len, exists) = param_value(shell, name, &mut cur);
                    if !exists && shell.opt_u {
                        shell.raise_xerr(name, b"unbound variable");
                        return close + 1;
                    }
                    let word = &seg[wstart..close];
                    let mut pat = [0u8; PATH_MAX];
                    let mut lit = [false; PATH_MAX];
                    let plen = pat_expand(shell, word, &mut pat, &mut lit);
                    let val = &cur[..cur_len];
                    let mut outv = [0u8; 64];
                    let mut on = 0usize;
                    if plen == 0 {
                        outv[..cur_len].copy_from_slice(val);
                        on = cur_len;
                    } else if mode == b'#' {
                        let cut = pat_trim_prefix(&pat[..plen], &lit, val, longest);
                        let rem = &val[cut..];
                        outv[..rem.len()].copy_from_slice(rem);
                        on = rem.len();
                    } else {
                        let cut = pat_trim_suffix(&pat[..plen], &lit, val, longest);
                        let rem = &val[..cut];
                        outv[..rem.len()].copy_from_slice(rem);
                        on = rem.len();
                    }
                    for &b in &outv[..on] {
                        push_char(w, q, wlen, b, quoted);
                    }
                    return close + 1;
                }
            }
        }
        /* `${NAME/pat/rep}`, `${NAME//pat/rep}`, `${NAME/#pat/rep}`,
         * `${NAME/%pat/rep}`: replace the first / every / a prefix / a suffix
         * match of a glob pattern with `rep` (an omitted `rep` deletes the
         * match, an omitted `/rep` does too). The pattern and the replacement
         * are expanded first (`${x/a/$x}`, `${x//$p/L}`); a quoted or escaped
         * byte in the pattern matches literally. A non-anchored empty pattern
         * leaves the value alone (`${x/}`), and a zero-length match never
         * replaces anything in the global form. (No star-then-slash examples
         * in this comment: Rust closes the block comment at that pair.) */
        {
            let mut k = ns;
            while k < len && is_var_char(seg[k]) {
                k += 1;
            }
            if k > ns && k < len && seg[k] == b'/' {
                let mut p = k + 1;
                let mut global = false;
                let mut anchor = 0u8;
                if p < len && seg[p] == b'/' {
                    global = true;
                    p += 1;
                } else if p < len && (seg[p] == b'#' || seg[p] == b'%') {
                    anchor = seg[p];
                    p += 1;
                }
                if let Some(close) = find_brace_close(seg, p) {
                    let name = &seg[ns..k];
                    let mut cur = [0u8; 64];
                    let (cur_len, exists) = param_value(shell, name, &mut cur);
                    if !exists && shell.opt_u {
                        shell.raise_xerr(name, b"unbound variable");
                        return close + 1;
                    }
                    let body = &seg[p..close];
                    let (pat_word, rep_word) = match find_body_slash(body) {
                        Some(sp) => (&body[..sp], &body[sp + 1..]),
                        None => (body, &body[body.len()..]),
                    };
                    let mut pat = [0u8; PATH_MAX];
                    let mut lit = [false; PATH_MAX];
                    let plen = pat_expand(shell, pat_word, &mut pat, &mut lit);
                    let mut rw = [0u8; PATH_MAX];
                    let mut rq = [false; PATH_MAX];
                    let mut rlen = 0usize;
                    /* Expanded unquoted so an unescaped `&` in the replacement
                     * is seen as unquoted (it stands for the matched text);
                     * `\&` keeps its quote mark and stays a literal `&`. */
                    expand_word(shell, rep_word, &mut rw, &mut rq, &mut rlen, false);
                    let val = &cur[..cur_len];
                    let mut outv = [0u8; PATH_MAX];
                    let mut on = 0usize;
                    let mut bnd = [0usize; 66];
                    let nb = boundaries(val, &mut bnd);
                    if plen == 0 && anchor == 0 {
                        outv[..cur_len].copy_from_slice(val);
                        on = cur_len;
                    } else if anchor == b'#' {
                        let mut best: Option<usize> = None;
                        for bi in 0..nb {
                            let e = bnd[bi];
                            if path::pat_match(&pat[..plen], &lit, &val[..e]) {
                                best = Some(e);
                            }
                        }
                        match best {
                            Some(e) => {
                                append_rep(&mut outv, &mut on, &rw, &rq, rlen, &val[..e]);
                                for &b in &val[e..] {
                                    if on < PATH_MAX {
                                        outv[on] = b;
                                        on += 1;
                                    }
                                }
                            }
                            None => {
                                outv[..cur_len].copy_from_slice(val);
                                on = cur_len;
                            }
                        }
                    } else if anchor == b'%' {
                        let mut hit: Option<usize> = None;
                        for bi in 0..nb {
                            let s = bnd[bi];
                            if path::pat_match(&pat[..plen], &lit, &val[s..]) {
                                hit = Some(s);
                                break;
                            }
                        }
                        match hit {
                            Some(s) => {
                                for &b in &val[..s] {
                                    if on < PATH_MAX {
                                        outv[on] = b;
                                        on += 1;
                                    }
                                }
                                append_rep(&mut outv, &mut on, &rw, &rq, rlen, &val[s..]);
                            }
                            None => {
                                outv[..cur_len].copy_from_slice(val);
                                on = cur_len;
                            }
                        }
                    } else {
                        let mut i = 0usize;
                        let mut stopped = false;
                        while i < cur_len && !stopped {
                            /* longest match starting at i; a zero-length match
                             * is not a match */
                            let mut best: Option<usize> = None;
                            let mut bi = nb;
                            while bi > 0 {
                                bi -= 1;
                                let e = bnd[bi];
                                if e < i {
                                    break;
                                }
                                if e > i && path::pat_match(&pat[..plen], &lit, &val[i..e]) {
                                    best = Some(e);
                                    break;
                                }
                            }
                            match best {
                                Some(e) => {
                                    append_rep(&mut outv, &mut on, &rw, &rq, rlen, &val[i..e]);
                                    i = e;
                                    if !global {
                                        stopped = true;
                                    }
                                }
                                None => {
                                    let nxt = next_boundary(&bnd[..nb], i);
                                    while i < nxt && on < PATH_MAX {
                                        outv[on] = val[i];
                                        on += 1;
                                        i += 1;
                                    }
                                }
                            }
                        }
                        if stopped {
                            while i < cur_len && on < PATH_MAX {
                                outv[on] = val[i];
                                on += 1;
                                i += 1;
                            }
                        }
                    }
                    for &b in &outv[..on] {
                        push_char(w, q, wlen, b, quoted);
                    }
                    return close + 1;
                }
            }
        }
        /* `${NAME:offset}` and `${NAME:offset:length}`: byte substring of a
         * variable or positional parameter, with the offset and length
         * evaluated as arithmetic expressions (`${x:1+1}`). Negative offsets
         * count from the end (`${x: -2}`); a negative length is an end offset
         * from the end as well and is refused when it would end before the
         * start. `${@:n}` / `${*:n}` slice the positional parameters, with
         * index 0 being `$0`. */
        {
            let mut k = ns;
            let mut is_at = false;
            let mut is_star = false;
            if k < len && (seg[k] == b'@' || seg[k] == b'*') {
                is_at = true;
                is_star = seg[k] == b'*';
                k += 1;
            } else {
                while k < len && is_var_char(seg[k]) {
                    k += 1;
                }
            }
            if k > ns && k < len && seg[k] == b':' {
                let body_start = k + 1;
                if let Some(close) = find_brace_close(seg, body_start) {
                    if !is_at {
                        let name = &seg[ns..k];
                        let mut tmp = [0u8; 64];
                        let (_, exists) = param_value(shell, name, &mut tmp);
                        if !exists && shell.opt_u {
                            shell.raise_xerr(name, b"unbound variable");
                            return close + 1;
                        }
                    }
                    let body = &seg[body_start..close];
                    let (off_s, len_s) = match find_top_colon(body) {
                        Some(c) => (&body[..c], Some(&body[c + 1..])),
                        None => (body, None),
                    };
                    let off = match eval_int(shell, off_s) {
                        Ok(v) => v,
                        Err(e) => {
                            if !shell.has_xerr() {
                                shell.set_arith_err(e);
                            }
                            return close + 1;
                        }
                    };
                    let lopt = match len_s {
                        Some(ls) => match eval_int(shell, ls) {
                            Ok(v) => Some(v),
                            Err(e) => {
                                if !shell.has_xerr() {
                                    shell.set_arith_err(e);
                                }
                                return close + 1;
                            }
                        },
                        None => None,
                    };
                    if is_at {
                        let total = 1 + shell.positional_count() as i64;
                        let start = if off < 0 { total.saturating_add(off) } else { off };
                        if start >= 0 && start < total {
                            let end = match lopt {
                                None => total,
                                Some(l) if l >= 0 => start.saturating_add(l).min(total),
                                Some(l) => {
                                    let e = total.saturating_add(l);
                                    if e < start {
                                        shell.set_arith_err("substring expression < 0");
                                        return close + 1;
                                    }
                                    e.min(total)
                                }
                            };
                            let (sep, sep_len) = if is_star {
                                ifs_star_sep(shell)
                            } else {
                                ([b' '; 4], 1usize)
                            };
                            let mut first = true;
                            let mut idx = start;
                            while idx < end {
                                let item: &[u8] = if idx == 0 {
                                    b"nsh"
                                } else {
                                    shell.positional(idx as usize).unwrap_or(b"")
                                };
                                if !first {
                                    for &b in &sep[..sep_len] {
                                        push_char(w, q, wlen, b, quoted);
                                    }
                                }
                                for &b in item {
                                    push_char(w, q, wlen, b, quoted);
                                }
                                first = false;
                                idx += 1;
                            }
                        }
                    } else {
                        let name = &seg[ns..k];
                        let mut cur = [0u8; 64];
                        let (cur_len, _exists) = param_value(shell, name, &mut cur);
                        let vlen = cur_len as i64;
                        let start = if off < 0 { vlen.saturating_add(off) } else { off };
                        if start >= 0 && start <= vlen {
                            let end = match lopt {
                                None => vlen,
                                Some(l) if l >= 0 => start.saturating_add(l).min(vlen),
                                Some(l) => {
                                    let e = vlen.saturating_add(l);
                                    if e < start {
                                        shell.set_arith_err("substring expression < 0");
                                        return close + 1;
                                    }
                                    e
                                }
                            };
                            if end > start {
                                for &b in &cur[start as usize..end as usize] {
                                    push_char(w, q, wlen, b, quoted);
                                }
                            }
                        }
                    }
                    return close + 1;
                }
            }
        }
        /* `${NAME^pat}`, `${NAME^^pat}`, `${NAME,pat}`, `${NAME,,pat}`: fold
         * the first (or every) character of the value to upper/lower case
         * when it matches `pat` (default `?`, any character). ASCII only,
         * like the rest of the shell's case folding. */
        {
            let mut k = ns;
            while k < len && is_var_char(seg[k]) {
                k += 1;
            }
            if k > ns && k < len && (seg[k] == b'^' || seg[k] == b',') {
                let name = &seg[ns..k];
                let op = seg[k];
                let mut all = false;
                let mut wstart = k + 1;
                if wstart < len && seg[wstart] == op {
                    all = true;
                    wstart += 1;
                }
                if let Some(close) = find_brace_close(seg, wstart) {
                    let mut cur = [0u8; 64];
                    let (cur_len, exists) = param_value(shell, name, &mut cur);
                    if !exists && shell.opt_u {
                        shell.raise_xerr(name, b"unbound variable");
                        return close + 1;
                    }
                    let word = &seg[wstart..close];
                    let mut pat = [0u8; PATH_MAX];
                    let mut lit = [false; PATH_MAX];
                    let mut plen = pat_expand(shell, word, &mut pat, &mut lit);
                    if plen == 0 {
                        pat[0] = b'?';
                        lit[0] = false;
                        plen = 1;
                    }
                    let mut outv = [0u8; 64];
                    outv[..cur_len].copy_from_slice(&cur[..cur_len]);
                    let upper = op == b'^';
                    let mut bnd = [0usize; 66];
                    let nb = boundaries(&cur[..cur_len], &mut bnd);
                    for bi in 0..nb.saturating_sub(1) {
                        if !all && bi > 0 {
                            break;
                        }
                        let s = bnd[bi];
                        let e = bnd[bi + 1];
                        let matched = if word.is_empty() {
                            true
                        } else {
                            path::pat_match(&pat[..plen], &lit, &cur[s..e])
                        };
                        if matched {
                            for j in s..e {
                                outv[j] = if upper {
                                    outv[j].to_ascii_uppercase()
                                } else {
                                    outv[j].to_ascii_lowercase()
                                };
                            }
                        }
                    }
                    for &b in &outv[..cur_len] {
                        push_char(w, q, wlen, b, quoted);
                    }
                    return close + 1;
                }
            }
        }
        /* `${!name}`: indirect expansion - the value of the variable whose
         * name is the value of `name` (`y=x; x=hi; echo ${!y}` -> `hi`).
         * Before this it was printed literally. An all-digit value is a
         * positional parameter, the same way `${NAME}` reads one, and the
         * reference itself may be positional (`${!1}`). A reference that is
         * unset is refused with `invalid indirect expansion`, one whose
         * value is not a valid variable name with `invalid variable name`,
         * like `${NAME:?word}` refuses the statement. `${!prefix*}` and
         * `${!prefix@}` list the sorted names of the variables that start
         * with `prefix`, joined by spaces (nsh stores variables in
         * assignment order, bash lists them sorted). */
        if ns < len && seg[ns] == b'!' {
            /* An empty prefix has no variable names to match: bash's
             * `${!}`, `${!*}` and `${!@}` all expand to nothing. */
            if ns + 1 < len && seg[ns + 1] == b'}' {
                return ns + 2;
            }
            if ns + 2 < len
                && (seg[ns + 1] == b'*' || seg[ns + 1] == b'@')
                && seg[ns + 2] == b'}'
            {
                return ns + 3;
            }
            let mut k = ns + 1;
            while k < len && is_var_char(seg[k]) {
                k += 1;
            }
            if k > ns + 1
                && k + 1 < len
                && (seg[k] == b'*' || seg[k] == b'@')
                && seg[k + 1] == b'}'
            {
                push_var_names_with_prefix(shell, &seg[ns + 1..k], w, q, wlen, quoted);
                return k + 2;
            }
            if k > ns + 1 && k < len && seg[k] == b'}' {
                let refname = &seg[ns + 1..k];
                let mut target = [0u8; 64];
                let (tlen, exists) = param_value(shell, refname, &mut target);
                if !exists {
                    if shell.opt_u && !refname.is_empty() && refname.iter().all(|b| b.is_ascii_digit()) {
                        let mut disp = [0u8; 33];
                        disp[0] = b'!';
                        let rn = refname.len().min(32);
                        disp[1..1 + rn].copy_from_slice(&refname[..rn]);
                        shell.raise_xerr(&disp[..1 + rn], b"unbound variable");
                    } else {
                        shell.raise_xerr(refname, b"invalid indirect expansion");
                    }
                    return k + 1;
                }
                let tname = &target[..tlen];
                let digits = !tname.is_empty() && tname.iter().all(|b| b.is_ascii_digit());
                let ident = !tname.is_empty()
                    && !tname[0].is_ascii_digit()
                    && tname.iter().all(|&b| is_var_char(b));
                if !digits && !ident {
                    shell.raise_xerr(tname, b"invalid variable name");
                    return k + 1;
                }
                let mut cur = [0u8; 64];
                let (clen, found) = param_value(shell, tname, &mut cur);
                if !found && shell.opt_u {
                    let mut disp = [0u8; 33];
                    disp[0] = b'!';
                    let rn = refname.len().min(32);
                    disp[1..1 + rn].copy_from_slice(&refname[..rn]);
                    shell.raise_xerr(&disp[..1 + rn], b"unbound variable");
                }
                for &b in &cur[..clen] {
                    push_char(w, q, wlen, b, quoted);
                }
                return k + 1;
            }
        }
        /* `${name@Q}`, `${name@K}`, `${name@U}`, `${name@u}`, `${name@L}`,
         * `${name@E}`, `${name@A}`, `${name@a}`: transform the value.
         * Q quotes it for reuse as shell input (`'a b'`, an embedded quote
         * becomes `'\''`), K is the same quoted text for a plain variable,
         * U/L fold the whole value to upper/lower case, u only the first
         * byte (ASCII, like the rest of the shell), E decodes ANSI-C
         * escapes (`v='a\tb'; echo "${v@E}"` prints a tab), A spells the
         * variable back as `name='value'` (see `push_a_quoted`), and a
         * lists attribute flags (none, so empty). A set-but-empty variable
         * quotes as `''`; an unset one expands to nothing. `${@@op}` /
         * `${*@op}` transform each positional parameter and join them with
         * spaces; `${@@A}` / `${*@A}` spell the whole list as
         * `set -- 'p1' 'p 2'` (nothing when there are no parameters, as in
         * bash). Any other operator refuses the statement with
         * `bad substitution` instead of handing back the untransformed
         * value. */
        {
            let mut k = ns;
            if ns < len && (seg[ns] == b'@' || seg[ns] == b'*') {
                k = ns + 1;
            } else {
                while k < len && is_var_char(seg[k]) {
                    k += 1;
                }
            }
            if k > ns && k < len && seg[k] == b'@' && k + 2 < len && seg[k + 2] == b'}' {
                let name = &seg[ns..k];
                let op = seg[k + 1];
                if matches!(op, b'Q' | b'K' | b'U' | b'u' | b'L' | b'E' | b'A' | b'a' | b'P') {
                    let at_start = *wlen;
                    if name == b"@" || name == b"*" {
                        let n = shell.positional_count();
                        if op == b'A' {
                            if n > 0 {
                                for &b in b"set --" {
                                    push_char(w, q, wlen, b, true);
                                }
                                for idx in 1..=n {
                                    push_char(w, q, wlen, b' ', true);
                                    if let Some(v) = shell.positional(idx) {
                                        push_a_quoted(v, w, q, wlen);
                                    }
                                }
                            }
                        } else {
                            for idx in 1..=n {
                                if idx > 1 {
                                    push_char(w, q, wlen, b' ', quoted);
                                }
                                if let Some(v) = shell.positional(idx) {
                                    push_at_op(shell, op, b"", v, w, q, wlen);
                                }
                            }
                        }
                    } else {
                        let mut cur = [0u8; 64];
                        let (clen, exists) = param_value(shell, name, &mut cur);
                        if exists {
                            push_at_op(shell, op, name, &cur[..clen], w, q, wlen);
                        } else if shell.opt_u {
                            shell.raise_xerr(name, b"unbound variable");
                        }
                    }
                    /* Unquoted `${v@op}` transforms the value and then the
                     * whole result is subject to $IFS field splitting and
                     * pathname expansion, exactly like an ordinary `$v`
                     * (bash prints `<'a><b'>` for `v='a b'; printf ...
                     * ${v@Q}` but keeps `"${v@Q}"` as one literal word).
                     * The @ helpers mark their output literal so the quoted
                     * path cannot re-parse quotes; clear that mark for every
                     * byte produced in the unquoted path. */
                    if !quoted {
                        for idx in at_start..*wlen {
                            q[idx] = false;
                        }
                    }
                    return k + 3;
                }
                let mut body = [0u8; 40];
                let mut bn = 0usize;
                body[bn] = b'$';
                body[bn + 1] = b'{';
                bn += 2;
                for &b in name {
                    if bn + 2 < body.len() {
                        body[bn] = b;
                        bn += 1;
                    }
                }
                body[bn] = b'@';
                body[bn + 1] = op;
                body[bn + 2] = b'}';
                bn += 3;
                shell.raise_xerr(&body[..bn], b"bad substitution");
                return k + 3;
            }
        }
        let mut k = ns;
        while k < len && is_var_char(seg[k]) {
            k += 1;
        }
        if k > ns && k < len && seg[k] == b'}' {
            let name = &seg[ns..k];
            if let Some(val) = shell.get_var(name) {
                for &b in val.iter() {
                    push_char(w, q, wlen, b, quoted);
                }
            } else if shell.opt_u {
                shell.raise_xerr(name, b"unbound variable");
            }
            return k + 1;
        }
        push_char(w, q, wlen, b'$', quoted);
        return i + 1;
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
        } else if shell.opt_u {
            shell.raise_xerr(name, b"unbound variable");
        }
        j
    } else {
        push_char(w, q, wlen, b'$', quoted);
        i + 1
    }
}

/// Expand the body of a double-quoted run that starts at `start` (the byte
/// just after the opening `"`), stopping at the closing `"` or the end of
/// the word. Backslash removes itself only before `$`, `` ` ``, `"`, `\`
/// and a newline; before anything else it stays. `$...` expands in quoted
/// mode, so the result never globs. Returns the index after the closing
/// quote.
fn expand_word_dq(
    shell: &mut Shell,
    word: &[u8],
    start: usize,
    w: &mut [u8; PATH_MAX],
    q: &mut [bool; PATH_MAX],
    wlen: &mut usize,
) -> usize {
    let mut k = start;
    while k < word.len() {
        let c = word[k];
        if c == b'"' {
            return k + 1;
        }
        if c == b'\\' && k + 1 < word.len() {
            let n = word[k + 1];
            if n == b'\n' {
                k += 2;
            } else if is_dq_escape(n) {
                push_char(w, q, wlen, n, true);
                k += 2;
            } else {
                push_char(w, q, wlen, b'\\', true);
                k += 1;
            }
            continue;
        }
        if c == b'$' {
            if k + 1 < word.len() && word[k + 1] == b'(' {
                finish_subst(shell, word, &mut k, w, q, wlen, true);
            } else {
                k = expand_var(shell, word, k, w, q, wlen, true);
            }
            continue;
        }
        push_char(w, q, wlen, c, true);
        k += 1;
    }
    k
}

/// Expand the `word` of a `${NAME:-word}`-style parameter expansion: `$VAR`,
/// `${...}`, `$(...)`, `$((...))`, `$'...'`, `$"..."`, quotes and backslash
/// escapes are expanded, every other byte is copied. `word` is a slice of
/// the same line buffer, so [`expand_var`] can walk it with the same rules
/// as the top level.
///
/// Quote removal happens here as it does in bash: `'...'` is literal text,
/// `"..."` / `$"..."` expand `$...` in quoted mode and drop the quotes, and
/// a backslash before nothing special is removed. Before this only `$` and
/// `\` were handled, so `${NOPE:-"a b"}` kept its double quotes,
/// `${NOPE:-$"hi"}` printed `$"hi"` and `${NOPE:-'$x'}` expanded inside
/// single quotes. A leading `~` / `~/` of an unquoted word expands to
/// `$HOME` (bash leaves it alone when the word sits inside double quotes).
fn expand_word(
    shell: &mut Shell,
    word: &[u8],
    w: &mut [u8; PATH_MAX],
    q: &mut [bool; PATH_MAX],
    wlen: &mut usize,
    quoted: bool,
) {
    let mut k = 0usize;
    if !quoted && !word.is_empty() && word[0] == b'~' && (word.len() == 1 || word[1] == b'/') {
        let mut home = [0u8; 64];
        let mut hn = 0usize;
        let mut have = false;
        if let Some(h) = shell.get_var(b"HOME") {
            hn = h.len().min(64);
            home[..hn].copy_from_slice(&h[..hn]);
            have = true;
        }
        if have {
            for &b in &home[..hn] {
                push_char(w, q, wlen, b, quoted);
            }
            let home_slash = hn > 0 && home[hn - 1] == b'/';
            k = if home_slash { 2 } else { 1 };
        }
    }
    while k < word.len() {
        let c = word[k];
        if c == b'$' {
            if k + 1 < word.len() && word[k + 1] == b'\'' {
                k = push_ansi_c(word, k, w, q, wlen);
            } else if k + 1 < word.len() && word[k + 1] == b'"' {
                k = expand_word_dq(shell, word, k + 2, w, q, wlen);
            } else if k + 1 < word.len() && word[k + 1] == b'(' {
                finish_subst(shell, word, &mut k, w, q, wlen, quoted);
            } else {
                k = expand_var(shell, word, k, w, q, wlen, quoted);
            }
        } else if c == b'\'' {
            k += 1;
            while k < word.len() && word[k] != b'\'' {
                push_char(w, q, wlen, word[k], true);
                k += 1;
            }
            if k < word.len() {
                k += 1;
            }
        } else if c == b'"' {
            k = expand_word_dq(shell, word, k + 1, w, q, wlen);
        } else if c == b'\\' && k + 1 < word.len() {
            push_char(w, q, wlen, word[k + 1], true);
            k += 2;
        } else {
            push_char(w, q, wlen, c, quoted);
            k += 1;
        }
    }
}

/// Value of a parameter named in `${...}`: an all-digit name is a positional
/// parameter (`0` is the shell name `nsh`), anything else a variable. Copies
/// at most 64 bytes into `cur` and returns `(length, exists)`.
fn param_value(shell: &Shell, name: &[u8], cur: &mut [u8; 64]) -> (usize, bool) {
    if !name.is_empty() && name.iter().all(|b| b.is_ascii_digit()) {
        let mut idx = 0usize;
        for &b in name {
            idx = idx.saturating_mul(10).saturating_add((b - b'0') as usize);
            if idx > 100000 {
                break;
            }
        }
        if idx == 0 {
            cur[..3].copy_from_slice(b"nsh");
            return (3, true);
        }
        if let Some(v) = shell.positional(idx) {
            let n = v.len().min(64);
            cur[..n].copy_from_slice(&v[..n]);
            return (n, true);
        }
        return (0, false);
    }
    if let Some(v) = shell.get_var(name) {
        let n = v.len().min(64);
        cur[..n].copy_from_slice(&v[..n]);
        return (n, true);
    }
    (0, false)
}

/// Names of the variables that start with `prefix`, sorted the way bash
/// lists them for `${!prefix*}` / `${!prefix@}` and joined by single spaces.
/// nsh keeps its variables in assignment order, so the sort is done here.
fn push_var_names_with_prefix(
    shell: &Shell,
    prefix: &[u8],
    w: &mut [u8; PATH_MAX],
    q: &mut [bool; PATH_MAX],
    wlen: &mut usize,
    quoted: bool,
) {
    let mut names: [&[u8]; super::VAR_MAX] = [b""; super::VAR_MAX];
    let mut n = 0usize;
    for idx in 0..shell.var_count() {
        if let Some((name, _)) = shell.var_at(idx) {
            if name.len() >= prefix.len() && &name[..prefix.len()] == prefix && n < names.len() {
                names[n] = name;
                n += 1;
            }
        }
    }
    for a in 1..n {
        let key = names[a];
        let mut b = a;
        while b > 0 && names[b - 1] > key {
            names[b] = names[b - 1];
            b -= 1;
        }
        names[b] = key;
    }
    for idx in 0..n {
        if idx > 0 {
            push_char(w, q, wlen, b' ', quoted);
        }
        for &c in names[idx] {
            push_char(w, q, wlen, c, quoted);
        }
    }
}

/// Append one value single-quoted for reuse as shell input (`'a b'`, a
/// quote inside as `'\''`). Shared by `${name@Q}`, `${name@K}` and the
/// value part of `${name@A}`.
fn push_q_quoted(
    val: &[u8],
    w: &mut [u8; PATH_MAX],
    q: &mut [bool; PATH_MAX],
    wlen: &mut usize,
) {
    push_char(w, q, wlen, b'\'', true);
    for &b in val {
        if b == b'\'' {
            push_char(w, q, wlen, b'\'', true);
            push_char(w, q, wlen, b'\\', true);
            push_char(w, q, wlen, b'\'', true);
            push_char(w, q, wlen, b'\'', true);
        } else {
            push_char(w, q, wlen, b, true);
        }
    }
    push_char(w, q, wlen, b'\'', true);
}

/// Append one value the way bash's `${name@A}` writes it: `'...'` when the
/// value is printable UTF-8 (a quote becomes `'\''`), `$'...'` when it
/// carries a control byte or is not valid UTF-8. Inside `$'...'` the short
/// escapes bash prints are used (`\a \b \E \f \n \r \t \v`, plus `\\` and
/// `\'`), every other control / invalid byte becomes a three-digit octal
/// escape (`\001`, `\037`, `\177`, `\200`). Plain UTF-8 text such as
/// `中文 a` stays in the single-quoted form, as bash does (probe459d/e.sh).
fn push_a_quoted(
    val: &[u8],
    w: &mut [u8; PATH_MAX],
    q: &mut [bool; PATH_MAX],
    wlen: &mut usize,
) {
    let valid_utf8 = core::str::from_utf8(val).is_ok();
    let needs_ansi = !valid_utf8 || val.iter().any(|&b| b < 0x20 || b == 0x7f);
    if !needs_ansi {
        push_q_quoted(val, w, q, wlen);
        return;
    }
    push_char(w, q, wlen, b'$', true);
    push_char(w, q, wlen, b'\'', true);
    for &b in val {
        let esc: u8 = match b {
            0x07 => b'a',
            0x08 => b'b',
            0x1b => b'E',
            0x0c => b'f',
            0x0a => b'n',
            0x0d => b'r',
            0x09 => b't',
            0x0b => b'v',
            b'\\' => b'\\',
            b'\'' => b'\'',
            _ => 0,
        };
        if esc != 0 {
            push_char(w, q, wlen, b'\\', true);
            push_char(w, q, wlen, esc, true);
        } else if b < 0x20 || b == 0x7f || (!valid_utf8 && b >= 0x80) {
            push_char(w, q, wlen, b'\\', true);
            push_char(w, q, wlen, b'0' + ((b >> 6) & 7), true);
            push_char(w, q, wlen, b'0' + ((b >> 3) & 7), true);
            push_char(w, q, wlen, b'0' + (b & 7), true);
        } else {
            push_char(w, q, wlen, b, true);
        }
    }
    push_char(w, q, wlen, b'\'', true);
}

/// Append `NAME=value` for `${name@A}`.
fn push_at_a(
    name: &[u8],
    val: &[u8],
    w: &mut [u8; PATH_MAX],
    q: &mut [bool; PATH_MAX],
    wlen: &mut usize,
) {
    for &b in name {
        push_char(w, q, wlen, b, true);
    }
    push_char(w, q, wlen, b'=', true);
    push_a_quoted(val, w, q, wlen);
}

/// Append `val` as decimal padded to `width` with `pad`.
fn push_prompt_num(
    val: u32,
    width: usize,
    pad: u8,
    w: &mut [u8; PATH_MAX],
    q: &mut [bool; PATH_MAX],
    wlen: &mut usize,
) {
    let mut digits = [0u8; 20];
    let mut n = 0usize;
    let mut v = val;
    if v == 0 {
        digits[0] = b'0';
        n = 1;
    } else {
        while v > 0 && n < digits.len() {
            digits[n] = b'0' + (v % 10) as u8;
            v /= 10;
            n += 1;
        }
    }
    for _ in n..width {
        push_char(w, q, wlen, pad, true);
    }
    for i in (0..n).rev() {
        push_char(w, q, wlen, digits[i], true);
    }
}

fn prompt_weekday_name(wd: u8, long: bool) -> &'static [u8] {
    let i = (wd % 7) as usize;
    if long {
        [b"Sunday".as_slice(), b"Monday", b"Tuesday", b"Wednesday",
         b"Thursday", b"Friday", b"Saturday"][i]
    } else {
        [b"Sun".as_slice(), b"Mon", b"Tue", b"Wed", b"Thu", b"Fri", b"Sat"][i]
    }
}

fn prompt_month_name(month: u8, long: bool) -> &'static [u8] {
    let i = month.saturating_sub(1).min(11) as usize;
    if long {
        [b"January".as_slice(), b"February", b"March", b"April", b"May",
         b"June", b"July", b"August", b"September", b"October", b"November",
         b"December"][i]
    } else {
        [b"Jan".as_slice(), b"Feb", b"Mar", b"Apr", b"May", b"Jun", b"Jul",
         b"Aug", b"Sep", b"Oct", b"Nov", b"Dec"][i]
    }
}

fn prompt_is_leap(year: u16) -> bool {
    (year % 4 == 0 && year % 100 != 0) || year % 400 == 0
}

fn prompt_day_of_year(t: &crate::sys::LocalTime) -> u32 {
    const BEFORE: [u32; 12] = [0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334];
    let m = (t.month as usize).clamp(1, 12);
    let mut d = BEFORE[m - 1] + t.day as u32;
    if m > 2 && prompt_is_leap(t.year) {
        d += 1;
    }
    d
}

fn prompt_hour12(hour: u8) -> u8 {
    let h = hour % 12;
    if h == 0 { 12 } else { h }
}

/// Minimal strftime used by `\D{format}` in `${name@P}`. Covers the date
/// and time conversions bash prompts use (`%a %A %b %B %C %d %D %e %F %H
/// %I %j %m %M %n %p %P %R %S %t %T %u %w %y %Y %%`); an unknown `%x` is
/// copied literally, the way glibc strftime writes it.
fn push_prompt_strftime(
    t: Option<&crate::sys::LocalTime>,
    fmt: &[u8],
    w: &mut [u8; PATH_MAX],
    q: &mut [bool; PATH_MAX],
    wlen: &mut usize,
) {
    let Some(t) = t else { return; };
    let mut k = 0usize;
    while k < fmt.len() {
        let c = fmt[k];
        if c != b'%' {
            push_char(w, q, wlen, c, true);
            k += 1;
            continue;
        }
        if k + 1 >= fmt.len() {
            push_char(w, q, wlen, b'%', true);
            break;
        }
        let d = fmt[k + 1];
        k += 2;
        match d {
            b'%' => push_char(w, q, wlen, b'%', true),
            b'n' => push_char(w, q, wlen, b'\n', true),
            b't' => push_char(w, q, wlen, b'\t', true),
            b'Y' => push_prompt_num(t.year as u32, 4, b'0', w, q, wlen),
            b'y' => push_prompt_num((t.year % 100) as u32, 2, b'0', w, q, wlen),
            b'C' => push_prompt_num((t.year / 100) as u32, 2, b'0', w, q, wlen),
            b'm' => push_prompt_num(t.month as u32, 2, b'0', w, q, wlen),
            b'd' => push_prompt_num(t.day as u32, 2, b'0', w, q, wlen),
            b'e' => push_prompt_num(t.day as u32, 2, b' ', w, q, wlen),
            b'H' => push_prompt_num(t.hour as u32, 2, b'0', w, q, wlen),
            b'I' => push_prompt_num(prompt_hour12(t.hour) as u32, 2, b'0', w, q, wlen),
            b'M' => push_prompt_num(t.minute as u32, 2, b'0', w, q, wlen),
            b'S' => push_prompt_num(t.second as u32, 2, b'0', w, q, wlen),
            b'p' => {
                for &b in if t.hour < 12 { b"AM".as_slice() } else { b"PM".as_slice() } {
                    push_char(w, q, wlen, b, true);
                }
            }
            b'P' => {
                for &b in if t.hour < 12 { b"am".as_slice() } else { b"pm".as_slice() } {
                    push_char(w, q, wlen, b, true);
                }
            }
            b'a' => {
                for &b in prompt_weekday_name(t.weekday, false) {
                    push_char(w, q, wlen, b, true);
                }
            }
            b'A' => {
                for &b in prompt_weekday_name(t.weekday, true) {
                    push_char(w, q, wlen, b, true);
                }
            }
            b'b' | b'h' => {
                for &b in prompt_month_name(t.month, false) {
                    push_char(w, q, wlen, b, true);
                }
            }
            b'B' => {
                for &b in prompt_month_name(t.month, true) {
                    push_char(w, q, wlen, b, true);
                }
            }
            b'j' => push_prompt_num(prompt_day_of_year(t), 3, b'0', w, q, wlen),
            b'u' => {
                let u = if t.weekday % 7 == 0 { 7 } else { t.weekday % 7 };
                push_prompt_num(u as u32, 1, b'0', w, q, wlen);
            }
            b'w' => push_prompt_num((t.weekday % 7) as u32, 1, b'0', w, q, wlen),
            b'F' => {
                let sub = b"%Y-%m-%d";
                push_prompt_strftime(Some(t), sub, w, q, wlen);
            }
            b'T' => {
                let sub = b"%H:%M:%S";
                push_prompt_strftime(Some(t), sub, w, q, wlen);
            }
            b'R' => {
                let sub = b"%H:%M";
                push_prompt_strftime(Some(t), sub, w, q, wlen);
            }
            b'D' => {
                let sub = b"%m/%d/%y";
                push_prompt_strftime(Some(t), sub, w, q, wlen);
            }
            _ => {
                push_char(w, q, wlen, b'%', true);
                push_char(w, q, wlen, d, true);
            }
        }
    }
}

/// `\w`: current directory, with `$HOME` abbreviated to `~` like Bash.
fn push_prompt_cwd_w(shell: &Shell, w: &mut [u8; PATH_MAX], q: &mut [bool; PATH_MAX], wlen: &mut usize) {
    let cwd = &shell.cwd[..shell.cwd_len];
    let raw_home = shell.get_var(b"HOME").unwrap_or(b"/");
    let mut hlen = raw_home.len();
    while hlen > 1 && raw_home[hlen - 1] == b'/' {
        hlen -= 1;
    }
    let home = &raw_home[..hlen];
    if hlen > 1 && cwd == home {
        push_char(w, q, wlen, b'~', true);
    } else if hlen > 1 && cwd.len() > hlen && &cwd[..hlen] == home && cwd[hlen] == b'/' {
        push_char(w, q, wlen, b'~', true);
        for &b in &cwd[hlen..] {
            push_char(w, q, wlen, b, true);
        }
    } else {
        for &b in cwd {
            push_char(w, q, wlen, b, true);
        }
    }
}

/// `\W`: basename of the current directory; `~` when it is `$HOME` itself,
/// `/` for the root.
fn push_prompt_cwd_w_basename(shell: &Shell, w: &mut [u8; PATH_MAX], q: &mut [bool; PATH_MAX], wlen: &mut usize) {
    let cwd = &shell.cwd[..shell.cwd_len];
    let raw_home = shell.get_var(b"HOME").unwrap_or(b"/");
    let mut hlen = raw_home.len();
    while hlen > 1 && raw_home[hlen - 1] == b'/' {
        hlen -= 1;
    }
    let home = &raw_home[..hlen];
    if hlen > 1 && cwd == home {
        push_char(w, q, wlen, b'~', true);
        return;
    }
    if cwd == b"/" || cwd.is_empty() {
        push_char(w, q, wlen, b'/', true);
        return;
    }
    let mut start = cwd.len();
    while start > 0 && cwd[start - 1] != b'/' {
        start -= 1;
    }
    if start >= cwd.len() {
        push_char(w, q, wlen, b'/', true);
    } else {
        for &b in &cwd[start..] {
            push_char(w, q, wlen, b, true);
        }
    }
}

fn push_prompt_version(short: bool, w: &mut [u8; PATH_MAX], q: &mut [bool; PATH_MAX], wlen: &mut usize) {
    let full = env!("NOVUS_VERSION").as_bytes();
    let mut n = full.len();
    if short {
        let mut dots = 0usize;
        let mut i = 0usize;
        while i < full.len() {
            if full[i] == b'.' {
                dots += 1;
                if dots == 2 {
                    n = i;
                    break;
                }
            }
            i += 1;
        }
    }
    for &b in &full[..n] {
        push_char(w, q, wlen, b, true);
    }
}

/// Decode a value the way `${name@P}` / Bash prompt expansion does: `\u`
/// user (`user`, matching the nsh prompt), `\h` / `\H` host (`novus`), `\w`
/// / `\W` cwd (home abbreviated with `~`), `\s` shell (`nsh`), `\v` / `\V`
/// OS version short/full, `\$` (`$`), `\d`, `\t`, `\T`, `\@`, `\A` and
/// `\D{format}` from the RTC clock, `\a \e \n \r \\` controls, `\nnn`
/// octal, `\[` / `\]` prompt markers dropped, and `\j` 0 / `\l console`.
/// `\!` and `\#` use the history position (nsh has no separate command
/// counter). Unknown `\x` stays literal, as Bash preserves `\b`, `\f`,
/// `\x..` and `\U...` in prompts.
fn push_prompt_value(
    shell: &Shell,
    val: &[u8],
    w: &mut [u8; PATH_MAX],
    q: &mut [bool; PATH_MAX],
    wlen: &mut usize,
) {
    let now = crate::sys::localtime();
    let mut k = 0usize;
    while k < val.len() {
        let c = val[k];
        if c != b'\\' {
            push_char(w, q, wlen, c, true);
            k += 1;
            continue;
        }
        if k + 1 >= val.len() {
            push_char(w, q, wlen, b'\\', true);
            k += 1;
            continue;
        }
        let e = val[k + 1];
        if e == b'D' && k + 2 < val.len() && val[k + 2] == b'{' {
            if let Some(rel) = val[k + 3..].iter().position(|&b| b == b'}') {
                let end = k + 3 + rel;
                push_prompt_strftime(now.as_ref(), &val[k + 3..end], w, q, wlen);
                k = end + 1;
                continue;
            }
        }
        if e >= b'0' && e <= b'7' {
            let mut v = 0u32;
            let mut d = 0usize;
            while d < 3 && k + 1 + d < val.len() && val[k + 1 + d] >= b'0' && val[k + 1 + d] <= b'7' {
                v = (v << 3) | (val[k + 1 + d] - b'0') as u32;
                d += 1;
            }
            let out = (v & 0xff) as u8;
            if out != 0 {
                push_char(w, q, wlen, out, true);
            }
            k += 1 + d;
            continue;
        }
        match e {
            b'a' => push_char(w, q, wlen, 0x07, true),
            b'e' => push_char(w, q, wlen, 0x1b, true),
            b'n' => push_char(w, q, wlen, b'\n', true),
            b'r' => push_char(w, q, wlen, b'\r', true),
            b'\\' => push_char(w, q, wlen, b'\\', true),
            b'$' => push_char(w, q, wlen, b'$', true),
            b'[' | b']' => {}
            b'u' => {
                for &b in b"user" {
                    push_char(w, q, wlen, b, true);
                }
            }
            b'h' | b'H' => {
                for &b in b"novus" {
                    push_char(w, q, wlen, b, true);
                }
            }
            b'w' => push_prompt_cwd_w(shell, w, q, wlen),
            b'W' => push_prompt_cwd_w_basename(shell, w, q, wlen),
            b's' => {
                for &b in b"nsh" {
                    push_char(w, q, wlen, b, true);
                }
            }
            b'v' => push_prompt_version(true, w, q, wlen),
            b'V' => push_prompt_version(false, w, q, wlen),
            b'd' => {
                if let Some(ref t) = now {
                    for &b in prompt_weekday_name(t.weekday, false) {
                        push_char(w, q, wlen, b, true);
                    }
                    push_char(w, q, wlen, b' ', true);
                    for &b in prompt_month_name(t.month, false) {
                        push_char(w, q, wlen, b, true);
                    }
                    push_char(w, q, wlen, b' ', true);
                    push_prompt_num(t.day as u32, 2, b' ', w, q, wlen);
                }
            }
            b't' => {
                if let Some(ref t) = now {
                    push_prompt_num(t.hour as u32, 2, b'0', w, q, wlen);
                    push_char(w, q, wlen, b':', true);
                    push_prompt_num(t.minute as u32, 2, b'0', w, q, wlen);
                    push_char(w, q, wlen, b':', true);
                    push_prompt_num(t.second as u32, 2, b'0', w, q, wlen);
                }
            }
            b'T' => {
                if let Some(ref t) = now {
                    push_prompt_num(prompt_hour12(t.hour) as u32, 2, b'0', w, q, wlen);
                    push_char(w, q, wlen, b':', true);
                    push_prompt_num(t.minute as u32, 2, b'0', w, q, wlen);
                    push_char(w, q, wlen, b':', true);
                    push_prompt_num(t.second as u32, 2, b'0', w, q, wlen);
                }
            }
            b'A' => {
                if let Some(ref t) = now {
                    push_prompt_num(t.hour as u32, 2, b'0', w, q, wlen);
                    push_char(w, q, wlen, b':', true);
                    push_prompt_num(t.minute as u32, 2, b'0', w, q, wlen);
                }
            }
            b'@' => {
                if let Some(ref t) = now {
                    push_prompt_num(prompt_hour12(t.hour) as u32, 2, b'0', w, q, wlen);
                    push_char(w, q, wlen, b':', true);
                    push_prompt_num(t.minute as u32, 2, b'0', w, q, wlen);
                    push_char(w, q, wlen, b' ', true);
                    for &b in if t.hour < 12 { b"AM".as_slice() } else { b"PM".as_slice() } {
                        push_char(w, q, wlen, b, true);
                    }
                }
            }
            b'j' => push_char(w, q, wlen, b'0', true),
            b'l' => {
                for &b in b"console" {
                    push_char(w, q, wlen, b, true);
                }
            }
            b'!' | b'#' => {
                push_prompt_num((shell.history_len() + 1) as u32, 1, b'0', w, q, wlen);
            }
            _ => {
                push_char(w, q, wlen, b'\\', true);
                push_char(w, q, wlen, e, true);
            }
        }
        k += 2;
    }
}

/// Apply the transform of `${name@op}` to one value and append the result
/// to the word buffer. Every byte is marked literal: the quotes `@Q` /
/// `@A` produce are data, not shell syntax, and the folded / decoded bytes
/// must not glob either.
///
/// `Q` quote (`'a b'`, embedded quote as `'\''`); `K` the scalar key form
/// bash prints for a plain variable, which is the same quoted text as `Q`;
/// `U` / `L` fold the whole value to ASCII upper/lower case and `u` only
/// the first byte; `E` decodes the value as if it were the body of
/// `$'...'` (same escapes, same NUL truncation, see `decode_ansi_c`);
/// `A` spells the variable back as `name='value'` (see `push_a_quoted`);
/// `a` lists attribute flags, of which nsh variables have none, so nothing;
/// `P` expands the value as a Bash prompt string (see `push_prompt_value`).
fn push_at_op(
    shell: &Shell,
    op: u8,
    name: &[u8],
    val: &[u8],
    w: &mut [u8; PATH_MAX],
    q: &mut [bool; PATH_MAX],
    wlen: &mut usize,
) {
    match op {
        b'Q' | b'K' => push_q_quoted(val, w, q, wlen),
        b'E' => {
            decode_ansi_c(val, 0, false, w, q, wlen);
        }
        b'A' => {
            /* `${1@A}` on a positional parameter expands to nothing in
             * bash; only named variables and `set --` (@ / *) have a
             * spelling. */
            let positional = !name.is_empty() && name.iter().all(|b| b.is_ascii_digit());
            if !positional {
                push_at_a(name, val, w, q, wlen);
            }
        }
        b'a' => {}
        b'P' => push_prompt_value(shell, val, w, q, wlen),
        b'U' => {
            for &b in val {
                push_char(w, q, wlen, b.to_ascii_uppercase(), true);
            }
        }
        b'L' => {
            for &b in val {
                push_char(w, q, wlen, b.to_ascii_lowercase(), true);
            }
        }
        b'u' => {
            for (idx, &b) in val.iter().enumerate() {
                let c = if idx == 0 { b.to_ascii_uppercase() } else { b };
                push_char(w, q, wlen, c, true);
            }
        }
        _ => {}
    }
}

fn pat_push(pat: &mut [u8; PATH_MAX], lit: &mut [bool; PATH_MAX], plen: &mut usize, b: u8, is_lit: bool) {
    if *plen < PATH_MAX {
        pat[*plen] = b;
        lit[*plen] = is_lit;
        *plen += 1;
    }
}

/// Expand one `$...` inside a pattern word into the pattern buffer, keeping
/// the quoting of the produced bytes: an expansion inside double quotes is
/// literal, an unquoted one may contribute wildcards.
#[allow(clippy::too_many_arguments)]
fn pat_dollar(
    shell: &mut Shell,
    word: &[u8],
    k: usize,
    pat: &mut [u8; PATH_MAX],
    lit: &mut [bool; PATH_MAX],
    plen: &mut usize,
    quoted: bool,
) -> usize {
    let mut tw = [0u8; PATH_MAX];
    let mut tq = [false; PATH_MAX];
    let mut tlen = 0usize;
    let next = if k + 1 < word.len() && word[k + 1] == b'(' {
        let mut kk = k;
        finish_subst(shell, word, &mut kk, &mut tw, &mut tq, &mut tlen, quoted);
        kk
    } else {
        expand_var(shell, word, k, &mut tw, &mut tq, &mut tlen, quoted)
    };
    for idx in 0..tlen {
        pat_push(pat, lit, plen, tw[idx], tq[idx]);
    }
    next
}

/// Expand the pattern word of `${NAME#pat}` and friends into `pat`/`lit`.
/// `$VAR`, `${...}`, `$(...)` and `$((...))` expand; `\x`, `'...'` and
/// `"..."` mark their bytes literal so a quoted `*` matches a `*`.
fn pat_expand(shell: &mut Shell, word: &[u8], pat: &mut [u8; PATH_MAX], lit: &mut [bool; PATH_MAX]) -> usize {
    let mut plen = 0usize;
    let mut k = 0usize;
    while k < word.len() {
        let c = word[k];
        if c == b'\\' && k + 1 < word.len() {
            pat_push(pat, lit, &mut plen, word[k + 1], true);
            k += 2;
        } else if c == b'\'' {
            k += 1;
            while k < word.len() && word[k] != b'\'' {
                pat_push(pat, lit, &mut plen, word[k], true);
                k += 1;
            }
            if k < word.len() {
                k += 1;
            }
        } else if c == b'"' {
            k = pat_dquote(shell, word, k + 1, pat, lit, &mut plen);
        } else if c == b'$' {
            if k + 1 < word.len() && word[k + 1] == b'\'' {
                /* `$'...'` in a pattern: decode the escapes into literal
                 * pattern bytes, so `${w%$'*'}` strips a real `*`. */
                let mut tw = [0u8; PATH_MAX];
                let mut tq = [false; PATH_MAX];
                let mut tlen = 0usize;
                k = push_ansi_c(word, k, &mut tw, &mut tq, &mut tlen);
                for idx in 0..tlen {
                    pat_push(pat, lit, &mut plen, tw[idx], true);
                }
            } else if k + 1 < word.len() && word[k + 1] == b'"' {
                k = pat_dquote(shell, word, k + 2, pat, lit, &mut plen);
            } else {
                k = pat_dollar(shell, word, k, pat, lit, &mut plen, false);
            }
        } else {
            pat_push(pat, lit, &mut plen, c, false);
            k += 1;
        }
    }
    plen
}

/// Double-quoted run inside a pattern word (`"..."`, `$"..."`): everything
/// is literal, `$...` expands in quoted mode and the backslash before `$`,
/// `` ` ``, `"`, `\` or a newline removes itself. `start` is the byte after
/// the opening quote; returns the index after the closing one.
fn pat_dquote(
    shell: &mut Shell,
    word: &[u8],
    start: usize,
    pat: &mut [u8; PATH_MAX],
    lit: &mut [bool; PATH_MAX],
    plen: &mut usize,
) -> usize {
    let mut k = start;
    while k < word.len() && word[k] != b'"' {
        if word[k] == b'\\' && k + 1 < word.len() && is_dq_escape(word[k + 1]) {
            pat_push(pat, lit, plen, word[k + 1], true);
            k += 2;
        } else if word[k] == b'$' {
            k = pat_dollar(shell, word, k, pat, lit, plen, true);
        } else {
            pat_push(pat, lit, plen, word[k], true);
            k += 1;
        }
    }
    if k < word.len() {
        k += 1;
    }
    k
}

fn char_len(b: u8) -> usize {
    if b < 0x80 {
        1
    } else if b & 0xE0 == 0xC0 {
        2
    } else if b & 0xF0 == 0xE0 {
        3
    } else if b & 0xF8 == 0xF0 {
        4
    } else {
        1
    }
}

/// Character boundaries of `v` (0 and `v.len()` included), so trimming never
/// cuts a UTF-8 sequence in half.
fn boundaries(v: &[u8], out: &mut [usize; 66]) -> usize {
    let mut n = 0usize;
    let mut p = 0usize;
    loop {
        out[n] = p;
        n += 1;
        if p >= v.len() || n >= out.len() {
            break;
        }
        let mut step = char_len(v[p]);
        if p + step > v.len() {
            step = 1;
        }
        p += step;
    }
    n
}

fn next_boundary(bnd: &[usize], i: usize) -> usize {
    for &b in bnd.iter() {
        if b > i {
            return b;
        }
    }
    i + 1
}

/// Byte index the value keeps from after `${NAME#pat}` (`longest == false`)
/// or `${NAME##pat}`; 0 when no prefix matches (value unchanged).
fn pat_trim_prefix(pat: &[u8], lit: &[bool], val: &[u8], longest: bool) -> usize {
    if pat.is_empty() {
        return 0;
    }
    let mut bnd = [0usize; 66];
    let nb = boundaries(val, &mut bnd);
    if longest {
        let mut k = nb;
        while k > 0 {
            k -= 1;
            if path::pat_match(pat, lit, &val[..bnd[k]]) {
                return bnd[k];
            }
        }
    } else {
        for k in 0..nb {
            if path::pat_match(pat, lit, &val[..bnd[k]]) {
                return bnd[k];
            }
        }
    }
    0
}

/// Byte index of the suffix removed by `${NAME%pat}` (`longest == false`) or
/// `${NAME%%pat}`; `val.len()` when no suffix matches (value unchanged).
fn pat_trim_suffix(pat: &[u8], lit: &[bool], val: &[u8], longest: bool) -> usize {
    if pat.is_empty() {
        return val.len();
    }
    let mut bnd = [0usize; 66];
    let nb = boundaries(val, &mut bnd);
    if longest {
        for k in 0..nb {
            if path::pat_match(pat, lit, &val[bnd[k]..]) {
                return bnd[k];
            }
        }
    } else {
        let mut k = nb;
        while k > 0 {
            k -= 1;
            if path::pat_match(pat, lit, &val[bnd[k]..]) {
                return bnd[k];
            }
        }
    }
    val.len()
}

/// First top-level `target` byte in the body of a `${...}` operator, skipping
/// backslash escapes, quotes and nested `${...}` / `$(...)`.
fn find_top(body: &[u8], target: u8) -> Option<usize> {
    let len = body.len();
    let mut p = 0usize;
    let mut brace = 0usize;
    let mut paren = 0usize;
    while p < len {
        let c = body[p];
        if c == b'\\' && p + 1 < len {
            p += 2;
            continue;
        }
        if c == b'\'' {
            p += 1;
            while p < len && body[p] != b'\'' {
                p += 1;
            }
            if p < len {
                p += 1;
            }
            continue;
        }
        if c == b'"' {
            p += 1;
            while p < len && body[p] != b'"' {
                if body[p] == b'\\' && p + 1 < len {
                    p += 2;
                } else {
                    p += 1;
                }
            }
            if p < len {
                p += 1;
            }
            continue;
        }
        if c == b'$' && p + 1 < len {
            if body[p + 1] == b'{' {
                brace += 1;
                p += 2;
                continue;
            }
            if body[p + 1] == b'(' {
                paren += 1;
                p += 2;
                continue;
            }
        }
        if c == b'}' && brace > 0 {
            brace -= 1;
            p += 1;
            continue;
        }
        if c == b')' && paren > 0 {
            paren -= 1;
            p += 1;
            continue;
        }
        if c == target && brace == 0 && paren == 0 {
            return Some(p);
        }
        p += 1;
    }
    None
}

fn find_body_slash(body: &[u8]) -> Option<usize> {
    find_top(body, b'/')
}

/// Append the expanded replacement `rw` to `outv`, replacing every unquoted
/// `&` with the text the pattern matched (the bash 5.2 replacement rule);
/// a quoted or backslash-escaped `&` stays a literal `&`.
fn append_rep(
    outv: &mut [u8; PATH_MAX],
    on: &mut usize,
    rw: &[u8],
    rq: &[bool],
    rlen: usize,
    matched: &[u8],
) {
    let mut k = 0usize;
    while k < rlen {
        if rw[k] == b'&' && !rq[k] {
            for &b in matched {
                if *on < PATH_MAX {
                    outv[*on] = b;
                    *on += 1;
                }
            }
        } else if *on < PATH_MAX {
            outv[*on] = rw[k];
            *on += 1;
        }
        k += 1;
    }
}

/// Index range [start, end) selected by a positional slice `${@:off[:len]}`.
/// `body` is the text after `${@:`. Index 0 is `$0`, 1..n are the positional
/// parameters. Out-of-range offsets select nothing; a negative length ending
/// before the start is an arithmetic error, as in the scalar substring path.
fn eval_pos_slice(shell: &mut Shell, body: &[u8]) -> Result<(i64, i64), &'static str> {
    let (off_s, len_s) = match find_top_colon(body) {
        Some(c) => (&body[..c], Some(&body[c + 1..])),
        None => (body, None),
    };
    let off = eval_int(shell, off_s)?;
    let lopt = match len_s {
        Some(ls) => Some(eval_int(shell, ls)?),
        None => None,
    };
    let total = 1 + shell.positional_count() as i64;
    let start = if off < 0 { total.saturating_add(off) } else { off };
    if start < 0 || start >= total {
        return Ok((0, 0));
    }
    let end = match lopt {
        None => total,
        Some(l) if l >= 0 => start.saturating_add(l).min(total),
        Some(l) => {
            let e = total.saturating_add(l);
            if e < start {
                return Err("substring expression < 0");
            }
            e.min(total)
        }
    };
    Ok((start, end))
}

fn find_top_colon(body: &[u8]) -> Option<usize> {
    find_top(body, b':')
}

/// Evaluate the offset/length expression of `${NAME:off:len}`: an empty or
/// blank expression is 0, anything else goes through the arithmetic evaluator.
fn eval_int(shell: &mut Shell, expr: &[u8]) -> Result<i64, &'static str> {
    let mut a = 0usize;
    let mut b = expr.len();
    while a < b && expr[a].is_ascii_whitespace() {
        a += 1;
    }
    while b > a && expr[b - 1].is_ascii_whitespace() {
        b -= 1;
    }
    if a == b {
        return Ok(0);
    }
    super::arith::eval(shell, &expr[a..b])
}

/// Index of the `}` that closes a braced parameter expansion whose body
/// starts at `start`; nested `${...}` pairs are balanced and a `}` inside
/// quotes, `$'...'`, `$(...)` or a backslash escape does not close it.
/// Shares the scanner's rule so `echo ${x:-'a}b'}` keeps the quoted `}` in
/// the default word instead of ending the expansion there. `None` when the
/// brace is never closed (the caller then leaves the text literal).
fn find_brace_close(seg: &[u8], start: usize) -> Option<usize> {
    super::scan::skip_param_body(seg, start)
}
