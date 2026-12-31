//! POSIX path normalisation for the shell.
//!
//! The kernel VFS keeps a single root with mount points and has no
//! `.`/`..` directory entries, and it resolves the path it is given relative
//! to the root. So the shell
//! must turn every command argument into a clean absolute path before
//! passing it down, using the current working directory as the base. This
//! module does that lexical folding (it never touches the file system, so it
//! cannot fail on a missing target - that is the caller's job).

pub const PATH_MAX: usize = 256;

/// Default home directory in the standard root tree. `Shell::new` publishes
/// the same value as $HOME; this constant is what `~` expands to when the
/// caller has no variable table.
pub const DEFAULT_HOME: &[u8] = b"/Users/alice";

/// Normalise `input` against `cwd` and write the result into `out`.
///
/// Returns the number of bytes written, or 0 when the result would not fit.
/// The result always begins with `/`. A leading `~` expands to the default
/// home directory. `..` is folded lexically and never escapes the root.
pub fn normalize(cwd: &[u8], input: &[u8], out: &mut [u8]) -> usize {
    if out.is_empty() {
        return 0;
    }

    let mut stack = [0u8; PATH_MAX];
    let mut slen: usize = 0;

    // Pick the base.
    let mut rest: &[u8] = input;
    let mut absolute = false;
    let mut home_base = false;
    if rest.first() == Some(&b'/') {
        absolute = true;
        rest = &rest[1..];
    } else if rest.first() == Some(&b'~') &&
        (rest.len() == 1 || rest[1] == b'/') {
        /* Only `~` and `~/...` name the home. `~name` is another user's
         * home and there is no user database here, so it stays an ordinary
         * relative component: folding it onto DEFAULT_HOME silently produced
         * "/Users/alice/name", a path nobody typed and nothing checks. */
        absolute = true;
        home_base = true;
        rest = &rest[1..];
        if rest.first() == Some(&b'/') {
            rest = &rest[1..];
        }
    }

    if absolute {
        slen = 0;
        if home_base {
            let mut h = 0;
            while h < DEFAULT_HOME.len() && slen < PATH_MAX {
                stack[slen] = DEFAULT_HOME[h];
                slen += 1;
                h += 1;
            }
        }
    } else {
        if cwd.len() >= PATH_MAX { return 0; }
        let mut j = 0;
        while j < cwd.len() && slen < PATH_MAX - 1 {
            stack[slen] = cwd[j];
            slen += 1;
            j += 1;
        }
        // Drop a trailing slash so appended components keep a single separator.
        while slen > 1 && stack[slen - 1] == b'/' {
            slen -= 1;
        }
    }

    // Tokenise `rest` on '/' and fold each component.
    let mut i = 0usize;
    while i <= rest.len() {
        let mut j = i;
        while j < rest.len() && rest[j] != b'/' {
            j += 1;
        }
        let comp = &rest[i..j];
        i = j + 1;
        if comp.is_empty() || (comp.len() == 1 && comp[0] == b'.') {
            continue;
        }
        if comp.len() == 2 && comp[0] == b'.' && comp[1] == b'.' {
            // Walk up one component, staying at the root.
            if slen == 0 || (slen == 1 && stack[0] == b'/') {
                slen = if slen == 0 { 0 } else { 1 };
            } else {
                let mut k = slen;
                while k > 1 && stack[k - 1] != b'/' {
                    k -= 1;
                }
                slen = k;
                /* `k` stops *on* the separator that closed the component we
                 * just left, so "/x/y/z" folded once becomes "/x/y/" and the
                 * next ".." in the same command sees a trailing slash, walks
                 * nowhere and returns the same buffer: "cd ../../.." from
                 * /x/y/z landed on /x/y/ instead of /. Drop the separator so
                 * every level of ".." really climbs one directory, which is
                 * also what keeps the result free of the trailing slash the
                 * callers assume (cp/mv compare canonical paths). */
                while slen > 1 && stack[slen - 1] == b'/' {
                    slen -= 1;
                }
            }
            continue;
        }
        let separator = slen == 0 || stack[slen - 1] != b'/';
        let need = comp.len() + usize::from(separator);
        if need >= PATH_MAX - slen { return 0; }
        if separator {
            stack[slen] = b'/';
            slen += 1;
        }
        stack[slen..slen + comp.len()].copy_from_slice(comp);
        slen += comp.len();
    }

    if slen == 0 {
        if PATH_MAX >= 1 {
            stack[0] = b'/';
            slen = 1;
        }
    }
    if slen > out.len() {
        return 0;
    }
    out[..slen].copy_from_slice(&stack[..slen]);
    slen
}

/// True when `name` matches the glob `pattern` (`*` matches any run, `?`
/// matches one codepoint, `[…]` matches one codepoint from a set). Literal
/// bytes compare byte-wise (no locale rules), but a `?` never lands in the
/// middle of a UTF-8 sequence.
pub fn glob_match(pattern: &[u8], name: &[u8]) -> bool {
    glob_match_ci(pattern, name, false)
}

/// `glob_match` with ASCII case folding, which is what `find -iname` needs.
/// Folded comparisons stay byte-wise: folding a multi-byte sequence would
/// need a Unicode case table the shell does not carry.
pub fn glob_match_ci(pattern: &[u8], name: &[u8], insensitive: bool) -> bool {
    glob_match_impl(pattern, name, insensitive)
}

/// Decode one UTF-8 scalar at `i`, returning it and the index just past it.
/// A byte that is not a well-formed lead byte stands for itself, so a name
/// holding invalid UTF-8 still advances one byte at a time instead of
/// skipping into the next character.
fn decode_scalar(n: &[u8], i: usize) -> (u32, usize) {
    let b0 = n[i];
    let len = if b0 < 0x80 {
        1
    } else if b0 & 0xE0 == 0xC0 {
        2
    } else if b0 & 0xF0 == 0xE0 {
        3
    } else if b0 & 0xF8 == 0xF0 {
        4
    } else {
        1
    };
    if len == 1 || i + len > n.len() {
        return (b0 as u32, i + 1);
    }
    let mut v = (b0 as u32) & (0x7F >> len);
    let mut k = 1;
    while k < len {
        let b = n[i + k];
        if b & 0xC0 != 0x80 {
            return (b0 as u32, i + 1);
        }
        v = (v << 6) | (b as u32 & 0x3F);
        k += 1;
    }
    (v, i + len)
}

/// ASCII case folding for one scalar; everything else passes through.
fn fold_scalar(c: u32) -> u32 {
    if (b'A' as u32..=b'Z' as u32).contains(&c) {
        c + 32
    } else {
        c
    }
}

fn lit_eq(a: u8, b: u8, insensitive: bool) -> bool {
    if insensitive {
        a.to_ascii_lowercase() == b.to_ascii_lowercase()
    } else {
        a == b
    }
}

/// Upper bound on the ranges one `[…]` set may carry. A set is matched
/// straight out of this array, so the shell needs no allocator; a pattern
/// with more ranges loses the extra ones, which only makes the set narrower.
const CLASS_RANGES: usize = 16;

/// Parse the bracket set starting at `start` (which holds `b'['`).
///
/// Returns `(negated, ranges, count, index past ']')`, or `None` when the set
/// is not closed before the end of the pattern - POSIX says an unterminated
/// `[` is an ordinary character, and so does every shell.
fn parse_set(p: &[u8], start: usize, insensitive: bool) -> Option<(bool, [(u32, u32); CLASS_RANGES], usize, usize)> {
    let mut i = start + 1;
    let mut negated = false;
    if i < p.len() && (p[i] == b'!' || p[i] == b'^') {
        negated = true;
        i += 1;
    }
    let mut ranges = [(0u32, 0u32); CLASS_RANGES];
    let mut count = 0usize;
    let mut first = true;
    while i < p.len() {
        // A ']' closes the set, except when it is the first member - that is
        // how a set matches a literal ']'.
        if p[i] == b']' && !first {
            return Some((negated, ranges, count, i + 1));
        }
        let (mut lo, next) = decode_scalar(p, i);
        i = next;
        let mut hi = lo;
        if i + 1 < p.len() && p[i] == b'-' && p[i + 1] != b']' {
            i += 1;
            let (v, after) = decode_scalar(p, i);
            hi = v;
            i = after;
        }
        if hi < lo {
            core::mem::swap(&mut lo, &mut hi);
        }
        if insensitive {
            lo = fold_scalar(lo);
            hi = fold_scalar(hi);
        }
        if count < CLASS_RANGES {
            ranges[count] = (lo, hi);
            count += 1;
        }
        first = false;
    }
    None
}

fn set_contains(ranges: &[(u32, u32)], count: usize, c: u32, negated: bool) -> bool {
    let mut hit = false;
    let mut k = 0;
    while k < count {
        if c >= ranges[k].0 && c <= ranges[k].1 {
            hit = true;
            break;
        }
        k += 1;
    }
    hit != negated
}

fn glob_match_impl(p: &[u8], n: &[u8], insensitive: bool) -> bool {
    let mut pi = 0;
    let mut ni = 0;
    while pi < p.len() {
        match p[pi] {
            b'*' => {
                // Collapse runs of '*'.
                while pi + 1 < p.len() && p[pi + 1] == b'*' {
                    pi += 1;
                }
                if pi + 1 == p.len() {
                    return true; // trailing '*' matches the rest
                }
                // Try every codepoint alignment for the remainder.
                let tail = &p[pi + 1..];
                let mut k = ni;
                loop {
                    if glob_match_impl(tail, &n[k..], insensitive) {
                        return true;
                    }
                    if k == n.len() {
                        break;
                    }
                    k = decode_scalar(n, k).1;
                }
                return false;
            }
            b'?' => {
                if ni >= n.len() {
                    return false;
                }
                pi += 1;
                ni = decode_scalar(n, ni).1;
            }
            b'[' => match parse_set(p, pi, insensitive) {
                Some((negated, ranges, count, next)) => {
                    if ni >= n.len() {
                        return false;
                    }
                    let (c, after) = decode_scalar(n, ni);
                    if !set_contains(&ranges[..], count, c, negated) {
                        return false;
                    }
                    pi = next;
                    ni = after;
                }
                // Unterminated set: '[' is just a character.
                None => {
                    if ni >= n.len() || !lit_eq(n[ni], p[pi], insensitive) {
                        return false;
                    }
                    pi += 1;
                    ni += 1;
                }
            },
            other => {
                if ni >= n.len() || !lit_eq(n[ni], other, insensitive) {
                    return false;
                }
                pi += 1;
                ni += 1;
            }
        }
    }
    ni == n.len()
}

/// Glob match for the patterns of `${NAME#pat}`, `${NAME%pat}` and
/// `${NAME/pat/rep}`: identical to [`glob_match`], except that `lit[i]` marks
/// the pattern byte at `i` as a literal. Quoting or backslash-escaping a
/// wildcard inside the pattern (`${x#a\*}`, `${x#"$p"}`) therefore matches the
/// byte itself instead of acting as `*`, `?` or `[...]`. `lit` may be shorter
/// than `pat` (missing entries read as not literal).
pub fn pat_match(pat: &[u8], lit: &[bool], name: &[u8]) -> bool {
    pat_match_impl(pat, lit, 0, name, 0)
}

fn pat_match_impl(p: &[u8], lit: &[bool], mut pi: usize, n: &[u8], mut ni: usize) -> bool {
    while pi < p.len() {
        if pi < lit.len() && lit[pi] {
            if ni >= n.len() || n[ni] != p[pi] {
                return false;
            }
            pi += 1;
            ni += 1;
            continue;
        }
        match p[pi] {
            b'*' => {
                while pi + 1 < p.len() && p[pi + 1] == b'*' && !(pi + 1 < lit.len() && lit[pi + 1]) {
                    pi += 1;
                }
                if pi + 1 == p.len() {
                    return true;
                }
                let mut k = ni;
                loop {
                    if pat_match_impl(p, lit, pi + 1, n, k) {
                        return true;
                    }
                    if k == n.len() {
                        break;
                    }
                    k = decode_scalar(n, k).1;
                }
                return false;
            }
            b'?' => {
                if ni >= n.len() {
                    return false;
                }
                pi += 1;
                ni = decode_scalar(n, ni).1;
            }
            b'[' => match parse_set(p, pi, false) {
                Some((negated, ranges, count, next)) => {
                    if ni >= n.len() {
                        return false;
                    }
                    let (c, after) = decode_scalar(n, ni);
                    if !set_contains(&ranges[..], count, c, negated) {
                        return false;
                    }
                    pi = next;
                    ni = after;
                }
                None => {
                    if ni >= n.len() || n[ni] != p[pi] {
                        return false;
                    }
                    pi += 1;
                    ni += 1;
                }
            },
            other => {
                if ni >= n.len() || n[ni] != other {
                    return false;
                }
                pi += 1;
                ni += 1;
            }
        }
    }
    ni == n.len()
}

/// Split `path` into `(dir, name)` at the last `/`. For a path with no
/// separator, `dir` is empty (caller uses the cwd).
pub fn split(path: &[u8]) -> (&[u8], &[u8]) {
    let mut slash = None;
    for (i, &b) in path.iter().enumerate() {
        if b == b'/' {
            slash = Some(i);
        }
    }
    match slash {
        Some(s) => (&path[..s], &path[s + 1..]),
        None => (&[], path),
    }
}
