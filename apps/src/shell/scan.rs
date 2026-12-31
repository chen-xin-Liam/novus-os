//! Top-level line scanner for `nsh`: cuts a command line into statements
//! (`;`, `&&`, `||`), a statement into pipeline stages (`|`), and answers
//! whether a statement asks for a background `&`.
//!
//! Every cut shares one quoting rule, [`skip_unit`]: a `'...'` run, a `"..."`
//! run (where a backslash escapes the next byte), a backslash escape outside
//! quotes, a whole `$( ... )` substitution and a whole `${ ... }` parameter
//! expansion each count as one opaque unit.
//! [`skip_subst`] is the bracket matcher itself; `parse.rs` uses it too, so
//! the line splitter and the tokeniser agree on where a substitution ends.
//!
//! Before this module, the three cuts each knew only about quotes:
//!
//! * `scan_sep` did not skip `$( ... )` at all, so `echo $(echo a; echo b)`
//!   was split at the inner `;` into `echo $(echo a` and `echo b)`.
//! * None of them honoured a backslash, so `echo it\'s; echo done` lost the
//!   second command to a phantom quote, and `echo a\|b` / `echo a\&b` were
//!   cut at a byte the tokeniser later turns back into a literal.
//! * `parse::finish_subst` counted every `)` it saw, so a `)` inside a quoted
//!   argument or escaped as `\)` closed the substitution early.
//!
//! The module has no dependencies (it is compiled standalone by
//! `scripts/shell-scan-selftest.sh`), so `trim` lives here and `mod.rs`
//! re-exports it under its old name.

/// Trim ASCII whitespace from both ends of `b`.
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

/// If `line[pos..]` starts with `$(`, return the index of the `)` that closes
/// it; `None` when it is not a substitution or is never closed.
///
/// Brackets inside single or double quotes do not count, a backslash-escaped
/// byte (inside double quotes or out) does not count, and nested `(` `)` are
/// balanced so `$(echo $(echo a))` closes at the outer bracket.
pub fn skip_subst(line: &[u8], pos: usize) -> Option<usize> {
    let len = line.len();
    if pos + 1 >= len || line[pos] != b'$' || line[pos + 1] != b'(' {
        return None;
    }
    let mut depth = 0usize;
    let mut q = 0u8;
    let mut p = pos + 1;
    while p < len {
        let d = line[p];
        if q == b'\'' {
            if d == b'\'' {
                q = 0;
            }
            p += 1;
            continue;
        }
        if q == 0 && d == b'$' && p + 1 < len && line[p + 1] == b'\'' {
            /* `$'...'` inside a substitution: a `)` in there belongs to the
             * string (`$(echo $'a)b')`), and a backslash escapes the next byte
             * so `$'\')'` does not end the string at `\'`. */
            match skip_ansi_c(line, p) {
                Some(close) => {
                    p = close;
                    continue;
                }
                None => return None,
            }
        }
        if q == b'"' {
            if d == b'\\' && p + 1 < len {
                p += 2;
                continue;
            }
            if d == b'"' {
                q = 0;
            }
            p += 1;
            continue;
        }
        match d {
            b'\\' => {
                p += 2;
                continue;
            }
            b'\'' | b'"' => q = d,
            b'(' => depth += 1,
            b')' => {
                depth -= 1;
                if depth == 0 {
                    return Some(p);
                }
            }
            _ => {}
        }
        p += 1;
    }
    None
}

/// If `line[pos..]` starts with `$'` (bash ANSI-C quoting), return the index
/// just past its closing `'`, or `None` when it is never closed. Inside
/// `$'...'` a backslash escapes the next byte even if that byte is `'`, so
/// `$'\''` and `$'a\\'` are single units; the plain single-quote rule (stop at
/// the first `'`) closed them in the wrong place and left the tail unterminated.
pub fn skip_ansi_c(line: &[u8], pos: usize) -> Option<usize> {
    let len = line.len();
    if pos + 1 >= len || line[pos] != b'$' || line[pos + 1] != b'\'' {
        return None;
    }
    let mut p = pos + 2;
    while p < len {
        if line[p] == b'\\' {
            p += 2;
            continue;
        }
        if line[p] == b'\'' {
            return Some(p + 1);
        }
        p += 1;
    }
    None
}

/// If `line[start..]` is the body of a braced parameter expansion (just
/// after `${`), return the index of the `}` that closes it; `None` when it
/// is never closed. A nested `${...}` opens another level (so
/// `${x:-${y:-a;b}}` closes at the outer brace); a `}` inside quotes,
/// `$'...'`, `$(...)` or escaped with a backslash does not close it. A
/// literal `{` is not a nesting level: bash closes `${x:-{}` at the first
/// `}`, leaving the trailing `}` as text.
///
/// `parse.rs` shares this through [`skip_param_body`] so the line splitter
/// and the word expander agree on where an expansion ends.
pub fn skip_param_body(line: &[u8], start: usize) -> Option<usize> {
    let len = line.len();
    let mut depth = 0usize;
    let mut p = start;
    while p < len {
        let d = line[p];
        if is_ansi_c(line, p) {
            match skip_ansi_c(line, p) {
                Some(close) => {
                    p = close;
                    continue;
                }
                None => return None,
            }
        }
        match d {
            b'\\' => {
                p += if p + 1 < len { 2 } else { 1 };
            }
            b'\'' => {
                p += 1;
                while p < len && line[p] != b'\'' {
                    p += 1;
                }
                if p >= len {
                    return None;
                }
                p += 1;
            }
            b'"' => {
                p += 1;
                let mut closed = false;
                while p < len {
                    if line[p] == b'\\' && p + 1 < len {
                        p += 2;
                        continue;
                    }
                    if line[p] == b'$' && p + 1 < len && line[p + 1] == b'(' {
                        match skip_subst(line, p) {
                            Some(close) => {
                                p = close + 1;
                                continue;
                            }
                            None => return None,
                        }
                    }
                    if line[p] == b'$' && p + 1 < len && line[p + 1] == b'{' {
                        match skip_param_body(line, p + 2) {
                            Some(close) => {
                                p = close + 1;
                                continue;
                            }
                            None => return None,
                        }
                    }
                    if line[p] == b'"' {
                        closed = true;
                        p += 1;
                        break;
                    }
                    p += 1;
                }
                if !closed {
                    return None;
                }
            }
            b'$' if p + 1 < len && line[p + 1] == b'(' => match skip_subst(line, p) {
                Some(close) => p = close + 1,
                None => return None,
            },
            b'$' if p + 1 < len && line[p + 1] == b'{' => {
                depth += 1;
                p += 2;
            }
            b'}' => {
                if depth == 0 {
                    return Some(p);
                }
                depth -= 1;
                p += 1;
            }
            _ => p += 1,
        }
    }
    None
}

/// If `line[pos..]` starts with `${`, return the index just past the `}`
/// that closes it; `None` when it is not a parameter expansion or is never
/// closed.
///
/// Top-level scanners treat the whole expansion as one opaque unit so a
/// `;`, `|`, `&` or `#` inside `${x:-a;b}` / `${x//a/&}` stays an operand
/// byte instead of splitting the statement or looking like a background job.
pub fn skip_param(line: &[u8], pos: usize) -> Option<usize> {
    let len = line.len();
    if pos + 1 >= len || line[pos] != b'$' || line[pos + 1] != b'{' {
        return None;
    }
    skip_param_body(line, pos + 2).map(|p| p + 1)
}

/// True when `line[pos..]` opens a `$'...'` ANSI-C quote.
fn is_ansi_c(line: &[u8], pos: usize) -> bool {
    pos + 1 < line.len() && line[pos] == b'$' && line[pos + 1] == b'\''
}

/// Skip one lexical unit that starts at `pos`: a quoted run, a backslash
/// escape, a `$'...'` ANSI-C string, a `$( ... )` substitution or a
/// `${ ... }` parameter expansion. Returns the index just past it, or
/// `line.len()` when an unterminated quote or substitution runs to the end.
pub fn skip_unit(line: &[u8], pos: usize) -> usize {
    let len = line.len();
    if pos >= len {
        return len;
    }
    if is_ansi_c(line, pos) {
        return skip_ansi_c(line, pos).unwrap_or(len);
    }
    match line[pos] {
        b'\\' => {
            if pos + 1 < len {
                pos + 2
            } else {
                len
            }
        }
        b'\'' => {
            let mut p = pos + 1;
            while p < len && line[p] != b'\'' {
                p += 1;
            }
            if p < len {
                p + 1
            } else {
                len
            }
        }
        b'"' => {
            let mut p = pos + 1;
            while p < len {
                if line[p] == b'\\' && p + 1 < len {
                    p += 2;
                    continue;
                }
                if line[p] == b'"' {
                    return p + 1;
                }
                p += 1;
            }
            len
        }
        b'$' if pos + 1 < len && line[pos + 1] == b'(' => match skip_subst(line, pos) {
            Some(close) => close + 1,
            None => len,
        },
        b'$' if pos + 1 < len && line[pos + 1] == b'{' => match skip_param(line, pos) {
            Some(end) => end,
            None => len,
        },
        _ => pos + 1,
    }
}

/// Does this statement carry a top-level `&` of its own? `&&` is a separator
/// and never reaches here (scan_sep cuts the statement at it), so any single
/// ampersand outside quotes, escapes and substitutions is a request for a
/// background job. `echo a\&b` is a literal `&` and must print.
pub fn has_bg_amp(stmt: &[u8]) -> bool {
    let mut pos = 0usize;
    while pos < stmt.len() {
        let c = stmt[pos];
        if c == b'\''
            || c == b'"'
            || c == b'\\'
            || is_ansi_c(stmt, pos)
            || (c == b'$' && pos + 1 < stmt.len() && (stmt[pos + 1] == b'(' || stmt[pos + 1] == b'{'))
        {
            pos = skip_unit(stmt, pos);
            continue;
        }
        if c == b'&' {
            /* `>&` and `<&` are descriptor duplications (`2>&1`): the `&` is
             * part of the redirection operator, not a background marker. The
             * whole-line check used to flag `cmd >out 2>&1` and refuse the
             * statement with "background jobs are not supported". */
            if pos > 0 && (stmt[pos - 1] == b'>' || stmt[pos - 1] == b'<') {
                pos += 1;
                continue;
            }
            return true;
        }
        pos += 1;
    }
    false
}

/// Where a `#` comment starts on `line`, or `line.len()` when there is none.
///
/// A `#` opens a comment only at the start of a word - the first byte of the
/// line or the first byte after blank or an unquoted operator - exactly as in
/// POSIX (2.3): `echo a#b` keeps `a#b`, `echo $#` keeps `#` (it is part of
/// the same word), `echo '#x'` and `echo \#x` are literals. Quoted runs,
/// backslash escapes and `$( ... )` are skipped as opaque units, so a `#`
/// inside a substitution is left to the substitution's own line scan.
///
/// Before this, nsh had no comments at all: `echo a # note` printed the note
/// as arguments, and a script line that began with `#` ran `#` as a command
/// and exited 127 ("#: command not found") - so any commented script stopped
/// at its first comment.
pub fn comment_start(line: &[u8]) -> usize {
    let len = line.len();
    let mut pos = 0usize;
    let mut in_word = false;
    while pos < len {
        let c = line[pos];
        if c == b'\''
            || c == b'"'
            || c == b'\\'
            || is_ansi_c(line, pos)
            || (c == b'$' && pos + 1 < len && (line[pos + 1] == b'(' || line[pos + 1] == b'{'))
        {
            pos = skip_unit(line, pos);
            in_word = true;
            continue;
        }
        if c == b'#' && !in_word {
            return pos;
        }
        if c == b' '
            || c == b'\t'
            || c == b'\r'
            || c == b'\n'
            || c == b';'
            || c == b'|'
            || c == b'&'
            || c == b'<'
            || c == b'>'
            || c == b'('
            || c == b')'
        {
            in_word = false;
        } else {
            in_word = true;
        }
        pos += 1;
    }
    len
}

/// Find the next statement separator (`;`, `&&`, `||`) at the top level
/// (outside quotes, escapes and substitutions). Returns `(sep_index, next_pos)`;
/// `sep_index == len` means end of line.
pub fn scan_sep(line: &[u8], mut pos: usize) -> (usize, usize) {
    let len = line.len();
    while pos < len {
        let c = line[pos];
        if c == b'\''
            || c == b'"'
            || c == b'\\'
            || is_ansi_c(line, pos)
            || (c == b'$' && pos + 1 < len && (line[pos + 1] == b'(' || line[pos + 1] == b'{'))
        {
            pos = skip_unit(line, pos);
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
pub fn sep_kind(line: &[u8], pos: usize) -> u8 {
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

/// Check a line for syntax problems that must be refused before any part of
/// it runs. Returns a short description of the first problem, or `None`.
///
/// Before this, the line was cut into statements and each piece was simply
/// run, so text that every POSIX shell rejects came out as a silent partial
/// run:
///
/// * `echo 'abc` and `echo "abc` ran `echo` with the unfinished word instead
///   of reporting the missing closing quote;
/// * `echo $(echo a` printed the text `$(echo a` literally;
/// * `echo a; ; echo b`, `; echo a`, `echo a |`, `| echo a`, `echo a &&` and
///   `echo a ||` dropped the empty piece and ran whatever was left, so a
///   typo or a pasted line with a missing operand looked accepted.
///
/// The rules are the ones the rest of the module already uses: quotes,
/// backslash escapes and `$( ... )` are opaque units (so a `;` or `|` inside
/// them is not an operator), a binary separator (`;`, `&&`, `||`, `|`) must
/// have a command before and after it, a trailing `;` or `&` is fine, and a
/// trailing `&&`/`||`/`|` is "unexpected end of file". Redirection operators
/// are skipped as operators, including `>&`/`<&` descriptor words, so
/// `echo a 2>&1 | wc -c` is valid syntax here (the fd restriction is a
/// separate, later check).
pub fn check_syntax(line: &[u8]) -> Option<&'static str> {
    let len = line.len();
    let mut i = 0usize;
    /* `empty` is true while the current simple command has no word yet (start
     * of line, or just after a separator/pipe). `after_op` is true right after
     * a separator or pipe; `missing` is true when the separator that was last
     * seen still needs a command after it (`&&`, `||`, `|`). */
    let mut empty = true;
    let mut after_op = false;
    let mut missing = false;
    /* Right after a single `|`: a `!` there is a syntax error in bash
     * (`echo hi | ! cat`), because `!` only negates a whole pipeline. */
    let mut after_pipe = false;
    /* True while the current command position holds only reserved `!`
     * words: `! ;` is accepted as an empty negated pipeline. */
    let mut bang_only = false;
    while i < len {
        let c = line[i];
        if c == b' ' || c == b'\t' || c == b'\r' || c == b'\n' {
            i += 1;
            continue;
        }
        if c == b'!' && empty {
            let boundary = i + 1 == len
                || matches!(
                    line[i + 1],
                    b' ' | b'\t' | b'\r' | b'\n' | b';' | b'|' | b'&' | b'<' | b'>' | b'(' | b')'
                );
            if boundary {
                if after_pipe {
                    return Some("unexpected token '!'");
                }
                bang_only = true;
                i += 1;
                continue;
            }
        }
        if is_ansi_c(line, i) {
            /* `$'...'` is one opaque word: a `;`/`|`/`#` inside does not
             * count, and it is an error when the closing `'` is missing
             * (bash: "unexpected EOF while looking for matching `''"). */
            match skip_ansi_c(line, i) {
                Some(p) => {
                    i = p;
                    empty = false;
                    after_op = false;
                    missing = false;
                    after_pipe = false;
                    bang_only = false;
                    continue;
                }
                None => return Some("unterminated single quote"),
            }
        }
        if c == b'\'' {
            let mut p = i + 1;
            while p < len && line[p] != b'\'' {
                p += 1;
            }
            if p >= len {
                return Some("unterminated single quote");
            }
            i = p + 1;
            empty = false;
            after_op = false;
            missing = false;
            after_pipe = false;
            bang_only = false;
            continue;
        }
        if c == b'"' {
            let mut p = i + 1;
            let mut closed = false;
            while p < len {
                if line[p] == b'\\' && p + 1 < len {
                    p += 2;
                    continue;
                }
                if line[p] == b'$' && p + 1 < len && line[p + 1] == b'(' {
                    match skip_subst(line, p) {
                        Some(close) => {
                            p = close + 1;
                            continue;
                        }
                        None => return Some("unterminated $("),
                    }
                }
                if line[p] == b'$' && p + 1 < len && line[p + 1] == b'{' {
                    match skip_param(line, p) {
                        Some(end) => {
                            p = end;
                            continue;
                        }
                        None => return Some("unterminated ${"),
                    }
                }
                if line[p] == b'"' {
                    closed = true;
                    p += 1;
                    break;
                }
                p += 1;
            }
            if !closed {
                return Some("unterminated double quote");
            }
            i = p;
            empty = false;
            after_op = false;
            missing = false;
            after_pipe = false;
            bang_only = false;
            continue;
        }
        if c == b'\\' {
            i += if i + 1 < len { 2 } else { 1 };
            empty = false;
            after_op = false;
            missing = false;
            after_pipe = false;
            bang_only = false;
            continue;
        }
        if c == b'$' && i + 1 < len && line[i + 1] == b'(' {
            match skip_subst(line, i) {
                Some(close) => {
                    i = close + 1;
                    empty = false;
                    after_op = false;
                    missing = false;
                    after_pipe = false;
                    bang_only = false;
                    continue;
                }
                None => return Some("unterminated $("),
            }
        }
        if c == b'$' && i + 1 < len && line[i + 1] == b'{' {
            /* `${ ... }` is one opaque word: a `;`, `|`, `&`, `#` or a quote
             * inside `${x:-a;b}` / `${x//a/&}` belongs to the expansion. */
            match skip_param(line, i) {
                Some(end) => {
                    i = end;
                    empty = false;
                    after_op = false;
                    missing = false;
                    after_pipe = false;
                    bang_only = false;
                    continue;
                }
                None => return Some("unterminated ${"),
            }
        }
        if c == b'(' || c == b')' {
            /* nsh has no subshell or function syntax, so a parenthesis
             * outside quotes, escapes and a `$( ... )` / `$(( ... ))` unit
             * cannot start or end anything: `echo $((1+2)))` and `echo (a)`
             * are syntax errors in bash, and the stray `)` used to be printed
             * as part of the argument (`3)`). */
            return Some(if c == b'(' { "unexpected token '('" } else { "unexpected token ')'" });
        }
        if c == b';' {
            if i + 1 < len && line[i + 1] == b';' {
                return Some("unexpected token ';;'");
            }
            if (empty && !bang_only) || after_op {
                return Some("unexpected token ';'");
            }
            i += 1;
            empty = true;
            after_op = true;
            missing = false;
            after_pipe = false;
            bang_only = false;
            continue;
        }
        if c == b'|' {
            if i + 1 < len && line[i + 1] == b'|' {
                if empty || after_op {
                    return Some("unexpected token '||'");
                }
                i += 2;
                empty = true;
                after_op = true;
                missing = true;
                after_pipe = false;
                bang_only = false;
                continue;
            }
            if empty || after_op {
                return Some("unexpected token '|'");
            }
            i += 1;
            empty = true;
            after_op = true;
            missing = true;
            after_pipe = true;
            bang_only = false;
            continue;
        }
        if c == b'&' {
            if i + 1 < len && line[i + 1] == b'&' {
                if empty || after_op {
                    return Some("unexpected token '&&'");
                }
                i += 2;
                empty = true;
                after_op = true;
                missing = true;
                after_pipe = false;
                bang_only = false;
                continue;
            }
            if empty || after_op {
                return Some("unexpected token '&'");
            }
            i += 1;
            empty = true;
            after_op = true;
            missing = false;
            after_pipe = false;
            bang_only = false;
            continue;
        }
        if c == b'<' || c == b'>' {
            /* Redirection operator: `>`, `>>`, `>&1`, `>&-`, `<`, `<<`,
             * `<&0`. It neither starts nor finishes a command word, so `empty`
             * and `after_op` stay as they are. */
            i += 1;
            if i < len && line[i] == c {
                i += 1;
            } else if i < len && line[i] == b'&' {
                i += 1;
                if i < len && line[i] == b'-' {
                    i += 1;
                } else {
                    while i < len && line[i].is_ascii_digit() {
                        i += 1;
                    }
                }
            }
            continue;
        }
        empty = false;
        after_op = false;
        missing = false;
        after_pipe = false;
        bang_only = false;
        i += 1;
    }
    if missing {
        return Some("unexpected end of file");
    }
    None
}

/// Split a statement into pipeline stages on top-level `|`. Fills `ranges`
/// (up to 8) and returns the count.
///
/// A `|` inside a quote, escaped with a backslash, or belonging to a
/// `$( ... )` substitution is not a stage boundary: the substitution one used
/// to be handled by a private loop here that ignored backslashes.
pub fn scan_pipe(stmt: &[u8], ranges: &mut [(usize, usize); 8]) -> usize {
    let len = stmt.len();
    let mut start = 0usize;
    let mut pos = 0usize;
    let mut count = 0usize;
    while pos <= len && count < ranges.len() {
        if pos < len {
            let c = stmt[pos];
            if c == b'\''
                || c == b'"'
                || c == b'\\'
                || is_ansi_c(stmt, pos)
                || (c == b'$' && pos + 1 < len && (stmt[pos + 1] == b'(' || stmt[pos + 1] == b'{'))
            {
                /* Quotes, escapes and `$( ... )` are opaque: a pipe inside
                 * `$(cat f | head -1)` belongs to the substitution, not to
                 * this statement (splitting there handed the second stage the
                 * text `head -1)` and left the substitution unterminated). */
                pos = skip_unit(stmt, pos);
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