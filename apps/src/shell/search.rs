//! Read-only text and path search builtins.
use super::{to_str, Cmd, Shell, Sink, Stdin, MAX_ARGS, PATH_MAX, SPILL_RAM};
use super::cmds::{dir_entry_at, DirPick};
use super::sed::{compile_grep_re, re_match_at, ReProg};
use crate::fs;
use core::cell::UnsafeCell;

fn fold(byte: u8, insensitive: bool) -> u8 {
    if insensitive { byte.to_ascii_lowercase() } else { byte }
}

/// Options `grep` understands. One struct so the file walk, the in-memory
/// pipeline buffer and the `-c` counter all select lines the same way.
#[derive(Clone, Copy, Default)]
struct GrepFlags {
    insensitive: bool,
    number: bool,
    count: bool,
    invert: bool,
    /// `-q`: decide, print nothing.
    quiet: bool,
    /// `-l`: print the names of the files that matched instead of the lines.
    names: bool,
    /// Pattern syntax: 0 = BRE (default), 1 = ERE (`-E`), 2 = fixed (`-F`).
    pattern_mode: u8,
    word: bool,
    whole_line: bool,
    only: bool,
    no_filename: bool,
    with_filename: bool,
    files_without: bool,
    silent: bool,
    recursive: bool,
    before: usize,
    after: usize,
    context_set: bool,
    max_count: Option<usize>,
    /// `--color`: 0 never, 1 always, 2 auto (only when the sink is a tty).
    color: u8,
    /// `-b`: print the byte offset of each output line (or match with -o).
    byte_offset: bool,
    /// `-Z`: terminate printed file names with NUL instead of ':' / newline.
    null_after_name: bool,
    /// Context group separator mode: 0 default `--`, 1 none, 2 custom.
    group_sep: u8,
    /// `-z/--null-data`: input records and output line terminators are NUL.
    null_data: bool,
    /// `-T/--initial-tab`: right-align numeric prefix fields to the input
    /// size's digit width and separate the text with a tab.
    initial_tab: bool,
    /// Binary handling: 0 default binary message, 1 text (-a), 2 without
    /// match (-I). Ignored under -z (NUL is the record separator).
    binary_files: u8,
    /// Directory handling: 0 read (default, error), 1 skip (-d skip), 2
    /// recurse (-d recurse / -r / -R).
    directories: u8,
}

impl GrepFlags {
    fn selects(&self, contains_needle: bool) -> bool {
        contains_needle != self.invert
    }
}

/// GNU grep omits the `-c` line in two "no line can be printed" cases: an
/// empty pattern with `-v` makes every line match, and an empty `-f FILE`
/// (no patterns at all) without `-v` matches nothing.
fn grep_count_suppressed(pats: &[&[u8]], flags: GrepFlags) -> bool {
    flags.max_count == Some(0)
        || (flags.invert && pats.iter().any(|p| p.is_empty()))
        || (pats.is_empty() && !flags.invert)
}

/// Decimal output without allocating.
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

const GREP_C_MATCH: &[u8] = b"\x1b[01;31m\x1b[K";
const GREP_C_RESET: &[u8] = b"\x1b[m\x1b[K";
const GREP_C_FILE: &[u8] = b"\x1b[35m\x1b[K";
const GREP_C_NUM: &[u8] = b"\x1b[32m\x1b[K";
const GREP_C_SEP: &[u8] = b"\x1b[36m\x1b[K";

const GREP_GSEP_MAX: usize = 256;
struct GsepBuf {
    bytes: [u8; GREP_GSEP_MAX],
    len: usize,
}
struct GsepCell(UnsafeCell<GsepBuf>);
unsafe impl Sync for GsepCell {}
static GREP_GSEP: GsepCell = GsepCell(UnsafeCell::new(GsepBuf {
    bytes: [0u8; GREP_GSEP_MAX],
    len: 0,
}));

fn grep_gsep_reset() {
    unsafe {
        (*GREP_GSEP.0.get()).len = 0;
    }
}

fn grep_gsep_set(val: &[u8]) -> bool {
    if val.len() > GREP_GSEP_MAX {
        return false;
    }
    unsafe {
        let g = &mut *GREP_GSEP.0.get();
        g.bytes[..val.len()].copy_from_slice(val);
        g.len = val.len();
    }
    true
}

struct WidthCell(UnsafeCell<usize>);
unsafe impl Sync for WidthCell {}
static GREP_FIELD_WIDTH: WidthCell = WidthCell(UnsafeCell::new(1));

fn grep_field_width_reset() {
    unsafe { *GREP_FIELD_WIDTH.0.get() = 1; }
}

fn digits_u64(mut v: u64) -> usize {
    let mut d = 1usize;
    while v >= 10 {
        v /= 10;
        d += 1;
    }
    d
}

fn grep_field_width_set_for_size(size: u64) {
    unsafe { *GREP_FIELD_WIDTH.0.get() = digits_u64(size); }
}

fn grep_field_width() -> usize {
    unsafe { *GREP_FIELD_WIDTH.0.get() }
}

fn emit_num_padded(out: &mut dyn Sink, v: u64, width: usize) {
    let d = digits_u64(v);
    let mut k = d;
    while k < width {
        out.write(b" ");
        k += 1;
    }
    emit_num(out, v);
}

fn emit_group_separator(flags: GrepFlags, color: bool, out: &mut dyn Sink) {
    if flags.group_sep == 1 {
        return;
    }
    if flags.group_sep == 2 {
        let (ptr, len) = unsafe {
            let g = &*GREP_GSEP.0.get();
            (g.bytes.as_ptr(), g.len)
        };
        let sep = unsafe { core::slice::from_raw_parts(ptr, len) };
        emit_maybe_color(out, color, GREP_C_SEP, sep);
    } else {
        emit_maybe_color(out, color, GREP_C_SEP, b"--");
    }
    out.write(b"\n");
}

fn grep_color_on(flags: GrepFlags, out: &dyn Sink) -> bool {
    match flags.color {
        1 => true,
        2 => out.is_tty(),
        _ => false,
    }
}

fn emit_maybe_color(out: &mut dyn Sink, on: bool, color: &[u8], text: &[u8]) {
    if on {
        out.write(color);
        out.write(text);
        out.write(GREP_C_RESET);
    } else {
        out.write(text);
    }
}

/// Prefix in GNU grep's default GREP_COLORS palette: file name magenta,
/// line number and byte offset green, separators cyan (each sequence ends
/// with `ESC[m ESC[K`). Field order is file, line number, byte offset.
struct BinaryCell(UnsafeCell<u8>);
unsafe impl Sync for BinaryCell {}
static GREP_BINARY_MODE: BinaryCell = BinaryCell(UnsafeCell::new(0));

fn grep_binary_reset() {
    unsafe { *GREP_BINARY_MODE.0.get() = 0; }
}

fn grep_binary_mode() -> u8 {
    unsafe { *GREP_BINARY_MODE.0.get() }
}

fn grep_binary_set(m: u8) {
    unsafe { *GREP_BINARY_MODE.0.get() = m; }
}

/// Detect a NUL byte in a freshly read chunk. Returns true when the caller
/// should abandon the file (-I: binary files are treated as no match).
fn grep_binary_check(flags: GrepFlags, chunk: &[u8]) -> bool {
    if flags.null_data || flags.binary_files == 1 {
        return false;
    }
    if grep_binary_mode() == 0 && chunk.contains(&0) {
        grep_binary_set(if flags.binary_files == 2 { 2 } else { 1 });
    }
    grep_binary_mode() == 2
}

fn emit_grep_prefix(
    label: Option<&[u8]>,
    flags: GrepFlags,
    lineno: u64,
    byte_off: u64,
    sep: u8,
    color: bool,
    out: &mut dyn Sink,
) {
    let sepb = [sep];
    if let Some(l) = label {
        emit_maybe_color(out, color, GREP_C_FILE, l);
        if flags.null_after_name {
            out.write(b"\0");
        } else {
            emit_maybe_color(out, color, GREP_C_SEP, &sepb);
        }
    }
    if flags.number {
        if color {
            out.write(GREP_C_NUM);
        }
        if flags.initial_tab {
            emit_num_padded(out, lineno, grep_field_width());
        } else {
            emit_num(out, lineno);
        }
        if color {
            out.write(GREP_C_RESET);
        }
        emit_maybe_color(out, color, GREP_C_SEP, &sepb);
    }
    if flags.byte_offset {
        if color {
            out.write(GREP_C_NUM);
        }
        if flags.initial_tab {
            emit_num_padded(out, byte_off, grep_field_width());
        } else {
            emit_num(out, byte_off);
        }
        if color {
            out.write(GREP_C_RESET);
        }
        emit_maybe_color(out, color, GREP_C_SEP, &sepb);
    }
    if flags.initial_tab && (label.is_some() || flags.number || flags.byte_offset) {
        out.write(b"\t");
    }
}

/// Write `line`, wrapping every non-empty leftmost/longest match in the
/// match color. Zero-width matches are skipped without consuming bytes.
fn emit_highlight_line(
    line: &[u8],
    pats: &[&[u8]],
    flags: GrepFlags,
    color: bool,
    out: &mut dyn Sink,
) {
    if !color || line.is_empty() {
        out.write(line);
        return;
    }
    let mut emitted = 0usize;
    let mut search = 0usize;
    while search <= line.len() {
        match find_any(line, pats, flags, search) {
            Some((s, e)) if e > s => {
                if s > emitted {
                    out.write(&line[emitted..s]);
                }
                out.write(GREP_C_MATCH);
                out.write(&line[s..e]);
                out.write(GREP_C_RESET);
                emitted = e;
                search = e;
            }
            Some((s, _)) => {
                if s >= line.len() {
                    break;
                }
                search = s + 1;
            }
            None => break,
        }
    }
    if emitted < line.len() {
        out.write(&line[emitted..]);
    }
}

fn emit_listed_name(name: &[u8], color: bool, null_term: bool, out: &mut dyn Sink) {
    emit_maybe_color(out, color, GREP_C_FILE, name);
    out.write(if null_term { b"\0" } else { b"\n" });
}

fn emit_count_label(label: &[u8], color: bool, null_term: bool, out: &mut dyn Sink) {
    emit_maybe_color(out, color, GREP_C_FILE, label);
    if null_term {
        out.write(b"\0");
    } else {
        emit_maybe_color(out, color, GREP_C_SEP, b":");
    }
}

const GREP_LINE_MAX: usize = 64 * 1024;
const GREP_PATS: usize = 8;

struct GrepStore {
    re: UnsafeCell<[ReProg; GREP_PATS]>,
    line: UnsafeCell<[u8; GREP_LINE_MAX]>,
}
unsafe impl Sync for GrepStore {}
static GREP: GrepStore = GrepStore {
    re: UnsafeCell::new([ReProg::blank(false); GREP_PATS]),
    line: UnsafeCell::new([0u8; GREP_LINE_MAX]),
};

fn grep_re_ptr(i: usize) -> *mut ReProg {
    unsafe { (GREP.re.get() as *mut ReProg).add(i) }
}
fn grep_line_ptr() -> *mut u8 {
    GREP.line.get() as *mut u8
}

const GREP_CTX_BUF: usize = 64 * 1024;
const GREP_CTX_LINES: usize = 64;

#[derive(Clone, Copy)]
struct CtxEntry {
    off: u32,
    len: u32,
    lineno: u64,
    byte_off: u64,
}

struct CtxData {
    buf: [u8; GREP_CTX_BUF],
    entries: [CtxEntry; GREP_CTX_LINES],
    n: usize,
    used: usize,
    after_left: usize,
    stop_after_ctx: bool,
    last_printed: u64,
    printed_any: bool,
}

impl CtxData {
    const fn blank() -> CtxData {
        CtxData {
            buf: [0u8; GREP_CTX_BUF],
            entries: [CtxEntry { off: 0, len: 0, lineno: 0, byte_off: 0 }; GREP_CTX_LINES],
            n: 0,
            used: 0,
            after_left: 0,
            stop_after_ctx: false,
            last_printed: 0,
            printed_any: false,
        }
    }
}

struct CtxCell(UnsafeCell<CtxData>);
unsafe impl Sync for CtxCell {}
static GREP_CTX: CtxCell = CtxCell(UnsafeCell::new(CtxData::blank()));

fn ctx_ptr() -> *mut CtxData {
    GREP_CTX.0.get()
}

fn grep_ctx_reset_run() {
    let c = ctx_ptr();
    unsafe {
        (*c).n = 0;
        (*c).used = 0;
        (*c).after_left = 0;
        (*c).stop_after_ctx = false;
        (*c).last_printed = 0;
        (*c).printed_any = false;
    }
}

fn grep_ctx_reset_file() {
    let c = ctx_ptr();
    unsafe {
        (*c).n = 0;
        (*c).used = 0;
        (*c).after_left = 0;
        (*c).stop_after_ctx = false;
        (*c).last_printed = 0;
    }
}

fn ctx_push(line: &[u8], lineno: u64, byte_off: u64, keep: usize) {
    if line.len() > GREP_CTX_BUF || keep == 0 {
        return;
    }
    let c = ctx_ptr();
    unsafe {
        while (*c).n > 0
            && ((*c).n >= keep || (*c).used + line.len() > GREP_CTX_BUF)
        {
            let evict = (*c).entries[0].len as usize;
            let entry_ptr = (*c).entries.as_mut_ptr();
            let mut i = 1usize;
            while i < (*c).n {
                let e = *entry_ptr.add(i);
                *entry_ptr.add(i - 1) = CtxEntry {
                    off: e.off - evict as u32,
                    len: e.len,
                    lineno: e.lineno,
                    byte_off: e.byte_off,
                };
                i += 1;
            }
            (*c).n -= 1;
            let buf_ptr = (*c).buf.as_mut_ptr();
            let used = (*c).used;
            let mut k = 0usize;
            while k + evict < used {
                *buf_ptr.add(k) = *buf_ptr.add(k + evict);
                k += 1;
            }
            (*c).used = used - evict;
        }
        let off = (*c).used;
        let buf_ptr = (*c).buf.as_mut_ptr();
        let mut k = 0usize;
        while k < line.len() {
            *buf_ptr.add(off + k) = line[k];
            k += 1;
        }
        let idx = (*c).n;
        (*c).entries[idx] = CtxEntry {
            off: off as u32,
            len: line.len() as u32,
            lineno,
            byte_off,
        };
        (*c).n = idx + 1;
        (*c).used = off + line.len();
    }
}

fn ctx_emit(
    line: &[u8],
    lineno: u64,
    byte_off: u64,
    label: Option<&[u8]>,
    flags: GrepFlags,
    selected: bool,
    pats: &[&[u8]],
    out: &mut dyn Sink,
) {
    let c = ctx_ptr();
    let last = unsafe { (*c).last_printed };
    if lineno <= last {
        return;
    }
    let color = grep_color_on(flags, out);
    let printed = unsafe { (*c).printed_any };
    if (last == 0 && printed) || (last != 0 && lineno > last + 1) {
        emit_group_separator(flags, color, out);
    }
    let sep = if selected { b':' } else { b'-' };
    emit_grep_prefix(label, flags, lineno, byte_off, sep, color, out);
    emit_highlight_line(line, pats, flags, color, out);
    out.write(&[if flags.null_data { 0 } else { b'\n' }]);
    unsafe {
        (*c).last_printed = lineno;
        (*c).printed_any = true;
    }
}

fn ctx_flush_before(
    label: Option<&[u8]>,
    flags: GrepFlags,
    pats: &[&[u8]],
    out: &mut dyn Sink,
) {
    let c = ctx_ptr();
    let n = unsafe { (*c).n };
    let mut i = 0usize;
    while i < n {
        let e = unsafe { (*c).entries[i] };
        let last = unsafe { (*c).last_printed };
        if e.lineno > last {
            let line = unsafe {
                let bp = (*c).buf.as_ptr();
                core::slice::from_raw_parts(bp.add(e.off as usize), e.len as usize)
            };
            ctx_emit(line, e.lineno, e.byte_off, label, flags, false, pats, out);
        }
        i += 1;
    }
}

fn word_byte(b: u8) -> bool {
    b.is_ascii_alphanumeric() || b == b'_'
}

fn boundary_ok(line: &[u8], s: usize, e: usize) -> bool {
    (s == 0 || !word_byte(line[s - 1])) && (e >= line.len() || !word_byte(line[e]))
}

fn lit_eq(line: &[u8], needle: &[u8], insensitive: bool) -> bool {
    if line.len() != needle.len() {
        return false;
    }
    for i in 0..needle.len() {
        if fold(line[i], insensitive) != fold(needle[i], insensitive) {
            return false;
        }
    }
    true
}

fn find_lit(line: &[u8], needle: &[u8], from: usize, flags: GrepFlags) -> Option<(usize, usize)> {
    if needle.is_empty() {
        if flags.whole_line {
            return if line.is_empty() { Some((0, 0)) } else { None };
        }
        if flags.word {
            let mut p = from;
            while p <= line.len() {
                if boundary_ok(line, p, p) {
                    return Some((p, p));
                }
                p += 1;
            }
            return None;
        }
        let at = from.min(line.len());
        return Some((at, at));
    }
    if flags.whole_line {
        if from != 0 || line.len() != needle.len() {
            return None;
        }
        if lit_eq(line, needle, flags.insensitive) {
            return Some((0, line.len()));
        }
        return None;
    }
    if from > line.len() || needle.len() > line.len() - from {
        return None;
    }
    let last = line.len() - needle.len();
    let mut s = from;
    while s <= last {
        let mut ok = true;
        for i in 0..needle.len() {
            if fold(line[s + i], flags.insensitive) != fold(needle[i], flags.insensitive) {
                ok = false;
                break;
            }
        }
        if ok {
            let e = s + needle.len();
            if !flags.word || boundary_ok(line, s, e) {
                return Some((s, e));
            }
        }
        s += 1;
    }
    None
}

fn find_re(idx: usize, line: &[u8], pat: &[u8], from: usize, flags: GrepFlags) -> Option<(usize, usize)> {
    if pat.is_empty() {
        return find_lit(line, pat, from, flags);
    }
    let prog = unsafe { &*grep_re_ptr(idx) };
    if flags.whole_line {
        if from != 0 {
            return None;
        }
        if let Some(e) = re_match_at(prog, line, 0, flags.insensitive, false, false) {
            if e == line.len() {
                return Some((0, line.len()));
            }
        }
        return None;
    }
    if from > line.len() {
        return None;
    }
    let mut s = from;
    while s <= line.len() {
        if let Some(e) = re_match_at(prog, line, s, flags.insensitive, false, false) {
            if !flags.word || boundary_ok(line, s, e) {
                return Some((s, e));
            }
        }
        s += 1;
    }
    None
}

/// Leftmost (then longest) match of any pattern at or after `from`.
fn find_any(line: &[u8], pats: &[&[u8]], flags: GrepFlags, from: usize) -> Option<(usize, usize)> {
    let mut best: Option<(usize, usize)> = None;
    let mut i = 0usize;
    while i < pats.len() {
        let m = if flags.pattern_mode == 2 {
            find_lit(line, pats[i], from, flags)
        } else {
            find_re(i, line, pats[i], from, flags)
        };
        if let Some((s, e)) = m {
            let better = match best {
                None => true,
                Some((bs, be)) => s < bs || (s == bs && e > be),
            };
            if better {
                best = Some((s, e));
            }
        }
        i += 1;
    }
    best
}

fn emit_span(
    line: &[u8],
    s: usize,
    e: usize,
    label: Option<&[u8]>,
    flags: GrepFlags,
    lineno: u64,
    byte_off: u64,
    out: &mut dyn Sink,
) {
    let color = grep_color_on(flags, out);
    emit_grep_prefix(label, flags, lineno, byte_off, b':', color, out);
    if color {
        out.write(GREP_C_MATCH);
        out.write(&line[s..e]);
        out.write(GREP_C_RESET);
    } else {
        out.write(&line[s..e]);
    }
    out.write(&[if flags.null_data { 0 } else { b'\n' }]);
}

fn emit_full_line(
    line: &[u8],
    pats: &[&[u8]],
    label: Option<&[u8]>,
    flags: GrepFlags,
    lineno: u64,
    byte_off: u64,
    out: &mut dyn Sink,
) {
    let color = grep_color_on(flags, out);
    emit_grep_prefix(label, flags, lineno, byte_off, b':', color, out);
    emit_highlight_line(line, pats, flags, color, out);
    out.write(&[if flags.null_data { 0 } else { b'\n' }]);
}

/// Process one complete line. Returns true when `-m` reached its cap.
#[allow(clippy::too_many_arguments)]
fn grep_line(
    line: &[u8],
    pats: &[&[u8]],
    flags: GrepFlags,
    lineno: u64,
    byte_off: u64,
    label: Option<&[u8]>,
    any: &mut bool,
    count: &mut usize,
    out: &mut dyn Sink,
) -> bool {
    if let Some(0) = flags.max_count {
        return true;
    }
    if grep_binary_mode() == 1 {
        /* Default binary mode matches/counts records (NUL and newline are
         * both separators) but prints only the final summary line. */
        let matched = find_any(line, pats, flags, 0).is_some();
        if !flags.selects(matched) {
            return false;
        }
        *count += 1;
        *any = true;
        return match flags.max_count {
            Some(m) => *count >= m,
            None => false,
        };
    }
    let matched = find_any(line, pats, flags, 0).is_some();
    let selected = flags.selects(matched);
    let ctx_on = !flags.only
        && flags.context_set
        && !(flags.quiet || flags.count || flags.names || flags.files_without);
    if ctx_on {
        let c = ctx_ptr();
        if unsafe { (*c).stop_after_ctx } {
            let left = unsafe { (*c).after_left };
            if left > 0 {
                /* GNU grep prints trailing context after -m hit its cap
                 * without match highlighting in normal mode; with -v the
                 * trailing context is still scanned and highlighted. */
                let ctx_pats: &[&[u8]] = if flags.invert { pats } else { &[] };
                ctx_emit(line, lineno, byte_off, label, flags, false, ctx_pats, out);
                unsafe { (*c).after_left = left - 1; }
                return left == 1;
            }
            return true;
        }
        if selected {
            *count += 1;
            *any = true;
            let reached = match flags.max_count {
                Some(m) => *count >= m,
                None => false,
            };
            if flags.before > 0 {
                ctx_flush_before(label, flags, pats, out);
            }
            ctx_emit(line, lineno, byte_off, label, flags, true, pats, out);
            if flags.before > 0 {
                ctx_push(line, lineno, byte_off, flags.before.min(GREP_CTX_LINES));
            }
            if flags.after > 0 {
                unsafe {
                    (*c).after_left = flags.after;
                    (*c).stop_after_ctx = reached;
                }
                return false;
            }
            return reached;
        }
        if flags.before > 0 {
            ctx_push(line, lineno, byte_off, flags.before.min(GREP_CTX_LINES));
        }
        let left = unsafe { (*c).after_left };
        if left > 0 {
            ctx_emit(line, lineno, byte_off, label, flags, false, pats, out);
            unsafe { (*c).after_left = left - 1; }
            if left == 1 && unsafe { (*c).stop_after_ctx } {
                return true;
            }
        }
        return false;
    }
    if !selected {
        return false;
    }
    *count += 1;
    *any = true;
    let reached = match flags.max_count {
        Some(m) => *count >= m,
        None => false,
    };
    if flags.quiet || flags.count || flags.names || flags.files_without {
        return reached;
    }
    if flags.only {
        if !flags.invert {
            let mut pos = 0usize;
            while pos <= line.len() {
                match find_any(line, pats, flags, pos) {
                    Some((s, e)) => {
                        if e > s {
                            emit_span(line, s, e, label, flags, lineno, byte_off + s as u64, out);
                            pos = e;
                        } else {
                            if s >= line.len() {
                                break;
                            }
                            pos = s + 1;
                        }
                    }
                    None => break,
                }
            }
        }
        return reached;
    }
    emit_full_line(line, pats, label, flags, lineno, byte_off, out);
    reached
}

/// Feed a chunk of bytes through the shared line buffer.
#[allow(clippy::too_many_arguments)]
fn grep_bytes(
    data: &[u8],
    pats: &[&[u8]],
    flags: GrepFlags,
    label: Option<&[u8]>,
    len: &mut usize,
    lineno: &mut u64,
    line_off: &mut u64,
    any: &mut bool,
    count: &mut usize,
    out: &mut dyn Sink,
) -> Result<bool, ()> {
    let lp = grep_line_ptr();
    let rec_sep = if flags.null_data { 0 } else { b'\n' };
    let binary_nul = grep_binary_mode() == 1;
    for &b in data {
        if b == rec_sep || (binary_nul && b == 0) {
            let line = unsafe { core::slice::from_raw_parts(lp, *len) };
            let stop = grep_line(line, pats, flags, *lineno, *line_off, label, any, count, out);
            *line_off += *len as u64 + 1;
            *len = 0;
            *lineno += 1;
            if stop {
                return Ok(true);
            }
        } else {
            if *len >= GREP_LINE_MAX {
                return Err(());
            }
            unsafe { *lp.add(*len) = b; }
            *len += 1;
        }
    }
    Ok(false)
}

#[allow(clippy::too_many_arguments)]
fn grep_finish_eof(
    pats: &[&[u8]],
    flags: GrepFlags,
    label: Option<&[u8]>,
    len: &mut usize,
    lineno: &mut u64,
    line_off: u64,
    any: &mut bool,
    count: &mut usize,
    out: &mut dyn Sink,
) -> bool {
    if *len > 0 {
        let lp = grep_line_ptr();
        let line = unsafe { core::slice::from_raw_parts(lp, *len) };
        let stop = grep_line(line, pats, flags, *lineno, line_off, label, any, count, out);
        *len = 0;
        *lineno += 1;
        stop
    } else {
        false
    }
}

fn grep_fd(
    fd: u64,
    pats: &[&[u8]],
    flags: GrepFlags,
    label: Option<&[u8]>,
    out: &mut dyn Sink,
) -> Result<(bool, usize), ()> {
    grep_ctx_reset_file();
    grep_binary_reset();
    let mut buf = [0u8; 4096];
    /* GNU decides binary/text from its first 32 KiB buffer. For seekable
     * inputs pre-scan that window before emitting any line so a NUL past the
     * first 4 KiB chunk still suppresses matching lines from the start. */
    if !flags.null_data && flags.binary_files != 1 {
        let cur = fs::lseek(fd, 0, fs::SEEK_CUR);
        if cur >= 0 {
            let mut scanned = 0usize;
            let mut found = false;
            while scanned < 32768 {
                let n = fs::read(fd, &mut buf);
                if n < 0 {
                    let _ = fs::lseek(fd, cur, fs::SEEK_SET);
                    return Err(());
                }
                if n == 0 {
                    break;
                }
                if buf[..n as usize].contains(&0) {
                    found = true;
                    break;
                }
                scanned += n as usize;
            }
            if fs::lseek(fd, cur, fs::SEEK_SET) < 0 {
                return Err(());
            }
            if found {
                if flags.binary_files == 2 {
                    return Ok((false, 0));
                }
                grep_binary_set(1);
            }
        }
    }
    let mut len = 0usize;
    let mut lineno = 1u64;
    let mut line_off = 0u64;
    let mut any = false;
    let mut count = 0usize;
    loop {
        let n = fs::read(fd, &mut buf);
        if n < 0 {
            return Err(());
        }
        if n == 0 {
            break;
        }
        if grep_binary_check(flags, &buf[..n as usize]) {
            return Ok((false, 0));
        }
        let stop = grep_bytes(
            &buf[..n as usize], pats, flags, label, &mut len, &mut lineno, &mut line_off,
            &mut any, &mut count, out,
        )?;
        if stop {
            return Ok((any, count));
        }
    }
    grep_finish_eof(pats, flags, label, &mut len, &mut lineno, line_off, &mut any, &mut count, out);
    Ok((any, count))
}

fn grep_mem(
    data: &[u8],
    pats: &[&[u8]],
    flags: GrepFlags,
    label: Option<&[u8]>,
    out: &mut dyn Sink,
) -> Result<(bool, usize), ()> {
    grep_ctx_reset_file();
    grep_binary_reset();
    if grep_binary_check(flags, data) {
        return Ok((false, 0));
    }
    let mut len = 0usize;
    let mut lineno = 1u64;
    let mut line_off = 0u64;
    let mut any = false;
    let mut count = 0usize;
    let stop = grep_bytes(data, pats, flags, label, &mut len, &mut lineno, &mut line_off, &mut any, &mut count, out)?;
    if !stop {
        grep_finish_eof(pats, flags, label, &mut len, &mut lineno, line_off, &mut any, &mut count, out);
    }
    Ok((any, count))
}

const GREP_USAGE: &[u8] = b"Usage: grep [OPTION]... PATTERNS [FILE]...\nTry 'grep --help' for more information.\n";
const GREP_HELP: &[u8] = b"Usage: grep [OPTION]... PATTERNS [FILE]...\nSearch for PATTERNS in each FILE.\nExample: grep -i 'hello world' menu.h main.c\nPATTERNS can contain multiple patterns separated by newlines.\n\nPattern selection and interpretation:\n  -E, --extended-regexp     PATTERNS are extended regular expressions\n  -F, --fixed-strings       PATTERNS are strings\n  -G, --basic-regexp        PATTERNS are basic regular expressions\n  -P, --perl-regexp         PATTERNS are Perl regular expressions\n  -e, --regexp=PATTERNS     use PATTERNS for matching\n  -f, --file=FILE           take PATTERNS from FILE\n  -i, --ignore-case         ignore case distinctions in patterns and data\n      --no-ignore-case      do not ignore case distinctions (default)\n  -w, --word-regexp         match only whole words\n  -x, --line-regexp         match only whole lines\n  -z, --null-data           a data line ends in 0 byte, not newline\n\nMiscellaneous:\n  -s, --no-messages         suppress error messages\n  -v, --invert-match        select non-matching lines\n  -V, --version             display version information and exit\n      --help                display this help text and exit\n\nOutput control:\n  -m, --max-count=NUM       stop after NUM selected lines\n  -b, --byte-offset         print the byte offset with output lines\n  -n, --line-number         print line number with output lines\n      --line-buffered       flush output on every line\n  -H, --with-filename       print file name with output lines\n  -h, --no-filename         suppress the file name prefix on output\n      --label=LABEL         use LABEL as the standard input file name prefix\n  -o, --only-matching       show only nonempty parts of lines that match\n  -q, --quiet, --silent     suppress all normal output\n      --binary-files=TYPE   assume that binary files are TYPE;\n                            TYPE is 'binary', 'text', or 'without-match'\n  -a, --text                equivalent to --binary-files=text\n  -I                        equivalent to --binary-files=without-match\n  -d, --directories=ACTION  how to handle directories;\n                            ACTION is 'read', 'recurse', or 'skip'\n  -D, --devices=ACTION      how to handle devices, FIFOs and sockets;\n                            ACTION is 'read' or 'skip'\n  -r, --recursive           like --directories=recurse\n  -R, --dereference-recursive  likewise, but follow all symlinks\n      --include=GLOB        search only files that match GLOB (a file pattern)\n      --exclude=GLOB        skip files that match GLOB\n      --exclude-from=FILE   skip files that match any file pattern from FILE\n      --exclude-dir=GLOB    skip directories that match GLOB\n  -L, --files-without-match  print only names of FILEs with no selected lines\n  -l, --files-with-matches  print only names of FILEs with selected lines\n  -c, --count               print only a count of selected lines per FILE\n  -T, --initial-tab         make tabs line up (if needed)\n  -Z, --null                print 0 byte after FILE name\n\nContext control:\n  -B, --before-context=NUM  print NUM lines of leading context\n  -A, --after-context=NUM   print NUM lines of trailing context\n  -C, --context=NUM         print NUM lines of output context\n  -NUM                      same as --context=NUM\n      --group-separator=SEP  print SEP on line between matches with context\n      --no-group-separator  do not print separator for matches with context\n      --color[=WHEN],\n      --colour[=WHEN]       use markers to highlight the matching strings;\n                            WHEN is 'always', 'never', or 'auto'\n  -U, --binary              do not strip CR characters at EOL (MSDOS/Windows)\n\nWhen FILE is '-', read standard input.  With no FILE, read '.' if\nrecursive, '-' otherwise.  With fewer than two FILEs, assume -h.\nExit status is 0 if any line is selected, 1 otherwise;\nif any error occurs and -q is not given, the exit status is 2.\n\nReport bugs to: bug-grep@gnu.org\nGNU grep home page: <https://www.gnu.org/software/grep/>\nGeneral help using GNU software: <https://www.gnu.org/gethelp/>\n";

/// Context lengths accept an optional sign; a leading '+' or '-0' is fine,
/// negative nonzero values are rejected, and huge values saturate like GNU's
/// strtoimax conversion.
fn parse_grep_ctx(v: &[u8]) -> Option<usize> {
    if v.is_empty() {
        return None;
    }
    let mut i = 0usize;
    let mut neg = false;
    if v[0] == b'+' || v[0] == b'-' {
        neg = v[0] == b'-';
        i = 1;
        if i >= v.len() {
            return None;
        }
    }
    let mut n = 0usize;
    let mut nonzero = false;
    while i < v.len() {
        let c = v[i];
        if !c.is_ascii_digit() {
            return None;
        }
        if c != b'0' {
            nonzero = true;
        }
        n = n.saturating_mul(10).saturating_add((c - b'0') as usize);
        i += 1;
    }
    if neg {
        if nonzero {
            return None;
        }
        return Some(0);
    }
    Some(n)
}

/// `-m NUM`: GNU parses a signed integer; negative means unlimited, +N works,
/// and overflow saturates to the largest magnitude.
fn parse_grep_max(v: &[u8]) -> Option<Option<usize>> {
    if v.is_empty() {
        return None;
    }
    let mut i = 0usize;
    let mut neg = false;
    if v[0] == b'+' || v[0] == b'-' {
        neg = v[0] == b'-';
        i = 1;
        if i >= v.len() {
            return None;
        }
    }
    let mut n = 0usize;
    let mut any = false;
    while i < v.len() {
        let c = v[i];
        if !c.is_ascii_digit() {
            return None;
        }
        any = true;
        n = n.saturating_mul(10).saturating_add((c - b'0') as usize);
        i += 1;
    }
    if !any {
        return None;
    }
    if neg {
        if n == 0 {
            Some(Some(0))
        } else {
            Some(None)
        }
    } else {
        Some(Some(n))
    }
}

fn grep_ctx_num(val: &[u8], out: &mut dyn Sink) -> Option<usize> {
    match parse_grep_ctx(val) {
        Some(n) => Some(n),
        None => {
            out.write(b"grep: ");
            out.write(val);
            out.write(b": invalid context length argument\n");
            None
        }
    }
}

/// GNU grep splits each `-e`/`--regexp` value on embedded newlines; every
/// newline yields another pattern (including a trailing empty one).
fn grep_add_inline_patterns<'a>(
    val: &'a [u8],
    pats: &mut [&'a [u8]; GREP_PATS],
    npats: &mut usize,
    out: &mut dyn Sink,
) -> bool {
    let mut st = 0usize;
    loop {
        let mut en = st;
        while en < val.len() && val[en] != b'\n' {
            en += 1;
        }
        if *npats >= GREP_PATS {
            out.write(b"grep: too many patterns\n");
            return false;
        }
        pats[*npats] = &val[st..en];
        *npats += 1;
        if en >= val.len() {
            break;
        }
        st = en + 1;
    }
    true
}

struct GrepRun {
    status: i32,
    any_err: bool,
}

/// Storage for patterns loaded from `-f FILE`: slices in `pats` point here,
/// so the bytes must outlive option parsing (and the whole grep call).
const GREP_PAT_BYTES: usize = 4096;
struct GrepPatBuf {
    bytes: [u8; GREP_PAT_BYTES],
    len: usize,
}
struct GrepPatCell(UnsafeCell<GrepPatBuf>);
unsafe impl Sync for GrepPatCell {}
static GREP_PAT: GrepPatCell = GrepPatCell(UnsafeCell::new(GrepPatBuf {
    bytes: [0u8; GREP_PAT_BYTES],
    len: 0,
}));

fn grep_pat_reset() {
    unsafe {
        (*GREP_PAT.0.get()).len = 0;
    }
}

/// Read one line per pattern, GNU style: a trailing newline terminates the
/// last line rather than creating another empty pattern; an empty file
/// contributes no patterns at all. `-` reads the source from stdin.
fn grep_load_pat_source(
    shell: &Shell,
    val: &[u8],
    stdin: &mut Stdin,
    pats: &mut [&[u8]; GREP_PATS],
    npats: &mut usize,
    out: &mut dyn Sink,
) -> bool {
    let cell = unsafe { &mut *GREP_PAT.0.get() };
    let base = cell.len;
    if base >= GREP_PAT_BYTES {
        out.write(b"grep: pattern file too large\n");
        return false;
    }
    let mut got = 0usize;
    if val == b"-" {
        if let Some(fd) = stdin.fd() {
            loop {
                if base + got >= GREP_PAT_BYTES {
                    let mut probe = [0u8; 1];
                    let r = fs::read(fd, &mut probe);
                    if r > 0 {
                        out.write(b"grep: pattern file too large\n");
                        return false;
                    }
                    if r < 0 {
                        out.write(b"grep: cannot read standard input\n");
                        return false;
                    }
                    break;
                }
                let dst = &mut cell.bytes[base + got..];
                let r = fs::read(fd, dst);
                if r == 0 {
                    break;
                }
                if r < 0 {
                    out.write(b"grep: cannot read standard input\n");
                    return false;
                }
                got += r as usize;
            }
        } else {
            loop {
                if base + got >= GREP_PAT_BYTES {
                    let mut probe = [0u8; 1];
                    if stdin.read(&mut probe) > 0 {
                        out.write(b"grep: pattern file too large\n");
                        return false;
                    }
                    break;
                }
                let dst = &mut cell.bytes[base + got..];
                let n = stdin.read(dst);
                if n == 0 {
                    break;
                }
                got += n;
            }
        }
    } else {
        let mut abs = [0u8; PATH_MAX];
        let n = shell.abs_path(val, &mut abs);
        let Some(fd) = (if n > 0 { fs::open(to_str(&abs[..n]), false) } else { None }) else {
            out.write(b"grep: ");
            out.write(val);
            out.write(b": No such file or directory\n");
            return false;
        };
        loop {
            if base + got >= GREP_PAT_BYTES {
                let mut probe = [0u8; 1];
                let r = fs::read(fd, &mut probe);
                if r > 0 {
                    fs::close(fd);
                    out.write(b"grep: pattern file too large\n");
                    return false;
                }
                if r < 0 {
                    fs::close(fd);
                    out.write(b"grep: ");
                    out.write(val);
                    out.write(b": cannot read file\n");
                    return false;
                }
                break;
            }
            let dst = &mut cell.bytes[base + got..];
            let r = fs::read(fd, dst);
            if r == 0 {
                break;
            }
            if r < 0 {
                fs::close(fd);
                out.write(b"grep: ");
                out.write(val);
                out.write(b": cannot read file\n");
                return false;
            }
            got += r as usize;
        }
        fs::close(fd);
    }
    cell.len = base + got;
    let region: &'static [u8] = unsafe {
        let ptr = GREP_PAT.0.get() as *const u8;
        core::slice::from_raw_parts(ptr.add(base), got)
    };
    let mut st = 0usize;
    while st < region.len() {
        let mut en = st;
        while en < region.len() && region[en] != b'\n' {
            en += 1;
        }
        if *npats >= GREP_PATS {
            out.write(b"grep: too many patterns\n");
            return false;
        }
        pats[*npats] = &region[st..en];
        *npats += 1;
        if en == region.len() {
            break;
        }
        st = en + 1;
    }
    true
}

const GREP_GLOB_BYTES: usize = 4096;
struct GlobBuf {
    bytes: [u8; GREP_GLOB_BYTES],
    len: usize,
}
struct GlobCell(UnsafeCell<GlobBuf>);
unsafe impl Sync for GlobCell {}
static GREP_GLOB: GlobCell = GlobCell(UnsafeCell::new(GlobBuf {
    bytes: [0u8; GREP_GLOB_BYTES],
    len: 0,
}));

fn grep_glob_reset() {
    unsafe {
        (*GREP_GLOB.0.get()).len = 0;
    }
}

/// `--exclude-from=FILE` appends one exclude rule per line at the current
/// position in the ordered include/exclude rule list (so later --include
/// options can override earlier excludes, as in GNU grep).
fn grep_load_exclude_from(
    shell: &Shell,
    val: &[u8],
    stdin: &mut Stdin,
    filter_globs: &mut [&[u8]; 32],
    filter_include: &mut [bool; 32],
    nfilter: &mut usize,
    out: &mut dyn Sink,
) -> bool {
    let cell = unsafe { &mut *GREP_GLOB.0.get() };
    let base = cell.len;
    if base >= GREP_GLOB_BYTES {
        out.write(b"grep: exclude file too large\n");
        return false;
    }
    let mut got = 0usize;
    if val == b"-" {
        if let Some(fd) = stdin.fd() {
            loop {
                if base + got >= GREP_GLOB_BYTES {
                    let mut probe = [0u8; 1];
                    let r = fs::read(fd, &mut probe);
                    if r > 0 {
                        out.write(b"grep: exclude file too large\n");
                        return false;
                    }
                    if r < 0 {
                        out.write(b"grep: cannot read standard input\n");
                        return false;
                    }
                    break;
                }
                let dst = &mut cell.bytes[base + got..];
                let r = fs::read(fd, dst);
                if r == 0 {
                    break;
                }
                if r < 0 {
                    out.write(b"grep: cannot read standard input\n");
                    return false;
                }
                got += r as usize;
            }
        } else {
            loop {
                if base + got >= GREP_GLOB_BYTES {
                    let mut probe = [0u8; 1];
                    if stdin.read(&mut probe) > 0 {
                        out.write(b"grep: exclude file too large\n");
                        return false;
                    }
                    break;
                }
                let dst = &mut cell.bytes[base + got..];
                let n = stdin.read(dst);
                if n == 0 {
                    break;
                }
                got += n;
            }
        }
    } else {
        let mut abs = [0u8; PATH_MAX];
        let n = shell.abs_path(val, &mut abs);
        let Some(fd) = (if n > 0 { fs::open(to_str(&abs[..n]), false) } else { None }) else {
            out.write(b"grep: ");
            out.write(val);
            out.write(b": No such file or directory\n");
            return false;
        };
        loop {
            if base + got >= GREP_GLOB_BYTES {
                let mut probe = [0u8; 1];
                let r = fs::read(fd, &mut probe);
                if r > 0 {
                    fs::close(fd);
                    out.write(b"grep: exclude file too large\n");
                    return false;
                }
                if r < 0 {
                    fs::close(fd);
                    out.write(b"grep: ");
                    out.write(val);
                    out.write(b": cannot read file\n");
                    return false;
                }
                break;
            }
            let dst = &mut cell.bytes[base + got..];
            let r = fs::read(fd, dst);
            if r == 0 {
                break;
            }
            if r < 0 {
                fs::close(fd);
                out.write(b"grep: ");
                out.write(val);
                out.write(b": cannot read file\n");
                return false;
            }
            got += r as usize;
        }
        fs::close(fd);
    }
    cell.len = base + got;
    let region: &'static [u8] = unsafe {
        let ptr = GREP_GLOB.0.get() as *const u8;
        core::slice::from_raw_parts(ptr.add(base), got)
    };
    let mut st = 0usize;
    while st < region.len() {
        let mut en = st;
        while en < region.len() && region[en] != b'\n' {
            en += 1;
        }
        if *nfilter >= filter_globs.len() {
            out.write(b"grep: too many file name patterns\n");
            return false;
        }
        filter_globs[*nfilter] = &region[st..en];
        filter_include[*nfilter] = false;
        *nfilter += 1;
        if en == region.len() {
            break;
        }
        st = en + 1;
    }
    true
}

fn grep_glob_any(name: &[u8], globs: &[&[u8]]) -> bool {
    let mut i = 0usize;
    while i < globs.len() {
        if name_matches(name, globs[i], false) {
            return true;
        }
        i += 1;
    }
    false
}

/// GNU grep's --include/--exclude rule: options form one ordered rule list;
/// the first rule's polarity is the default for unmatched names, and the
/// last matching rule wins when several globs match.
fn grep_file_included(name: &[u8], globs: &[&[u8]], include: &[bool]) -> bool {
    if globs.is_empty() {
        return true;
    }
    let mut keep = !include[0];
    let mut i = 0usize;
    while i < globs.len() {
        if name_matches(name, globs[i], false) {
            keep = include[i];
        }
        i += 1;
    }
    keep
}

fn grep_basename(path: &[u8]) -> &[u8] {
    let mut i = path.len();
    while i > 0 {
        i -= 1;
        if path[i] == b'/' {
            return &path[i + 1..];
        }
    }
    path
}

/// Search one regular file already resolved to an absolute path. `shown` is
/// what diagnostics and -l/-L print; `label` is the filename prefix used for
/// matching lines / -c, when the caller decided filenames should be shown.
fn grep_one_file(
    abs: &str,
    shown: &[u8],
    label: Option<&[u8]>,
    pats: &[&[u8]],
    flags: GrepFlags,
    out: &mut dyn Sink,
    run: &mut GrepRun,
) -> bool {
    let Some(fd) = fs::open(abs, false) else {
        if !flags.silent {
            out.write(b"grep: ");
            out.write(shown);
            out.write(b": No such file or directory\n");
        }
        run.any_err = true;
        return false;
    };
    if flags.initial_tab {
        if let Ok(st) = fs::fstat(fd) {
            grep_field_width_set_for_size(st.size);
        } else {
            grep_field_width_reset();
        }
    }
    let outcome = grep_fd(fd, pats, flags, label, out);
    fs::close(fd);
    let binary_hit = grep_binary_mode() == 1
        && flags.binary_files == 0
        && !flags.null_data;
    match outcome {
        Ok((hit, count)) => {
            if hit {
                run.status = 0;
            }
            if binary_hit && hit && !flags.quiet && !flags.count && !flags.names
                && !flags.files_without && !flags.silent
            {
                let name = label.unwrap_or(shown);
                out.write(b"grep: ");
                out.write(name);
                out.write(b": binary file matches\n");
            }
            if !flags.quiet {
                let color = grep_color_on(flags, out);
                if flags.files_without {
                    if count == 0 {
                        emit_listed_name(shown, color, flags.null_after_name, out);
                    }
                } else if flags.names {
                    if hit {
                        emit_listed_name(shown, color, flags.null_after_name, out);
                    }
                } else if flags.count {
                    if !grep_count_suppressed(pats, flags) {
                        if let Some(l) = label {
                            emit_count_label(l, color, flags.null_after_name, out);
                        }
                        emit_num(out, count as u64);
                        out.write(b"\n");
                    }
                }
            }
            flags.quiet && hit
        }
        Err(()) => {
            if !flags.silent {
                out.write(b"grep: ");
                out.write(shown);
                out.write(b": cannot read file\n");
            }
            run.any_err = true;
            false
        }
    }
}

/// Depth-first recursive walk for `grep -r/-R`. Uses dir_entry_at so only one
/// directory descriptor is alive at a time (same constraint as find/rm -r).
fn grep_walk_dir(
    dir_disp: &[u8],
    dir_abs: &[u8],
    pats: &[&[u8]],
    flags: GrepFlags,
    filter_globs: &[&[u8]],
    filter_include: &[bool],
    exclude_dirs: &[&[u8]],
    out: &mut dyn Sink,
    run: &mut GrepRun,
) -> bool {
    let mut index = 0usize;
    loop {
        let entry = match dir_entry_at(to_str(dir_abs), index) {
            DirPick::Entry(e) => e,
            DirPick::End => return false,
            DirPick::Unopenable => {
                if !flags.silent {
                    out.write(b"grep: ");
                    out.write(dir_disp);
                    out.write(b": cannot open directory\n");
                }
                run.any_err = true;
                return false;
            }
            DirPick::Unreadable => {
                if !flags.silent {
                    out.write(b"grep: ");
                    out.write(dir_disp);
                    out.write(b": cannot read directory\n");
                }
                run.any_err = true;
                return false;
            }
        };
        index += 1;
        let name = &entry.name[..entry.name_len];
        if name.is_empty() || name == b"." || name == b".." {
            continue;
        }
        let sep = usize::from(!dir_disp.is_empty() && !dir_disp.ends_with(b"/"));
        let dlen = dir_disp.len() + sep + name.len();
        let asep = usize::from(!dir_abs.ends_with(b"/"));
        let alen = dir_abs.len() + asep + name.len();
        if dlen >= PATH_MAX - 1 || alen >= PATH_MAX - 1 {
            if !flags.silent {
                out.write(b"grep: path too long under ");
                out.write(dir_disp);
                out.write(b"\n");
            }
            run.any_err = true;
            continue;
        }
        let mut child_disp = [0u8; PATH_MAX];
        child_disp[..dir_disp.len()].copy_from_slice(dir_disp);
        if sep != 0 {
            child_disp[dir_disp.len()] = b'/';
        }
        child_disp[dir_disp.len() + sep..dlen].copy_from_slice(name);
        let mut child_abs = [0u8; PATH_MAX];
        child_abs[..dir_abs.len()].copy_from_slice(dir_abs);
        if asep != 0 {
            child_abs[dir_abs.len()] = b'/';
        }
        child_abs[dir_abs.len() + asep..alen].copy_from_slice(name);
        let cd = &child_disp[..dlen];
        let ca = &child_abs[..alen];
        if entry.mode == fs::MODE_DIR {
            if !grep_glob_any(name, exclude_dirs)
                && grep_walk_dir(
                    cd, ca, pats, flags, filter_globs, filter_include, exclude_dirs, out, run,
                )
            {
                return true;
            }
        } else if entry.mode == fs::MODE_FILE {
            if !grep_file_included(name, filter_globs, filter_include) {
                continue;
            }
            let label = if flags.no_filename { None } else { Some(cd) };
            if grep_one_file(to_str(ca), cd, label, pats, flags, out, run) {
                return true;
            }
        }
    }
}

fn grep_stdin_run(
    stdin: &mut Stdin,
    pats: &[&[u8]],
    flags: GrepFlags,
    label: Option<&[u8]>,
    stdin_label: &[u8],
    out: &mut dyn Sink,
) -> i32 {
    
    if flags.initial_tab {
        /* GNU uses the input size when stdin is a regular file and the
         * full 20-digit u64 width when it is a pipe / unknown size. */
        let mut w = 20usize;
        if stdin.is_regular_file() {
            if let Some(fd) = stdin.fd() {
                if let Ok(st) = fs::fstat(fd) {
                    w = digits_u64(st.size);
                }
            }
        }
        unsafe { *GREP_FIELD_WIDTH.0.get() = w; }
    }
    let result = if let Some(fd) = stdin.fd() {
        grep_fd(fd, pats, flags, label, out)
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
        grep_mem(&buf[..len], pats, flags, label, out)
    };
    let binary_stdin = grep_binary_mode() == 1
        && flags.binary_files == 0
        && !flags.null_data;
    let (any, count) = match result {
        Ok(v) => v,
        Err(()) => {
            if !flags.silent {
                out.write(b"grep: cannot read standard input\n");
            }
            return 2;
        }
    };
    if binary_stdin && any && !flags.quiet && !flags.count && !flags.names
        && !flags.files_without && !flags.silent
    {
        out.write(b"grep: ");
        out.write(stdin_label);
        out.write(b": binary file matches\n");
    }
    if !flags.quiet {
        let color = grep_color_on(flags, out);
        if flags.files_without {
            if count == 0 {
                emit_listed_name(stdin_label, color, flags.null_after_name, out);
            }
        } else if flags.names {
            if any {
                emit_listed_name(stdin_label, color, flags.null_after_name, out);
            }
        } else if flags.count {
            if !grep_count_suppressed(pats, flags) {
                if let Some(l) = label {
                    emit_count_label(l, color, flags.null_after_name, out);
                }
                emit_num(out, count as u64);
                out.write(b"\n");
            }
        }
    }
    return if any { 0 } else { 1 };
}

/// GNU getopt_long accepts unique prefixes of long options and reports
/// ambiguous prefixes in declaration order. Keep that order here.
const GREP_LONG_OPTS: [&[u8]; 50] = [
    b"after-context", b"basic-regexp", b"before-context", b"binary-files",
    b"byte-offset", b"binary", b"context", b"color", b"colour", b"count",
    b"devices", b"directories", b"dereference-recursive", b"extended-regexp",
    b"exclude", b"exclude-from", b"exclude-dir", b"fixed-regexp", b"file",
    b"files-with-matches", b"files-without-match", b"fixed-strings",
    b"group-separator", b"help", b"include", b"ignore-case", b"initial-tab",
    b"invert-match", b"label", b"line-buffered", b"line-number",
    b"line-regexp", b"max-count", b"no-ignore-case", b"no-filename",
    b"no-group-separator", b"no-messages", b"null", b"null-data",
    b"only-matching", b"perl-regexp", b"quiet", b"recursive", b"regexp", b"silent", b"text",
    b"unix-byte-offsets", b"version", b"with-filename", b"word-regexp",
];

pub(super) fn cmd_grep(shell: &mut Shell, cmd: &Cmd, stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut flags = GrepFlags::default();
    let mut pats: [&[u8]; GREP_PATS] = [b""; GREP_PATS];
    let mut npats = 0usize;
    let mut has_pattern_source = false;
    let mut stdin_label: &[u8] = b"(standard input)";
    let mut want_help = false;
    let mut want_version = false;
    grep_pat_reset();
    grep_glob_reset();
    grep_gsep_reset();
    grep_field_width_reset();
    let mut filter_globs: [&[u8]; 32] = [b""; 32];
    let mut filter_include: [bool; 32] = [false; 32];
    let mut nfilter = 0usize;
    let mut exclude_dirs: [&[u8]; 8] = [b""; 8];
    let mut nexclude_dirs = 0usize;
    let mut index = 1usize;
    let mut operands: [&[u8]; MAX_ARGS] = [&[]; MAX_ARGS];
    let mut nops = 0usize;
    let mut operands_only = false;
    while index < cmd.argc {
        let a = cmd.argv[index];
        if operands_only || a.len() < 2 || a[0] != b'-' {
            if nops < MAX_ARGS {
                operands[nops] = a;
                nops += 1;
            }
            index += 1;
            continue;
        }
        if a == b"--" {
            operands_only = true;
            index += 1;
            continue;
        }
        if a[1] == b'-' {
            let body = &a[2..];
            let mut eq_at = None;
            let mut k = 0;
            while k < body.len() {
                if body[k] == b'=' {
                    eq_at = Some(k);
                    break;
                }
                k += 1;
            }
            let raw_name = match eq_at { Some(k) => &body[..k], None => body };
            let eq = eq_at.map(|k| &body[k + 1..]);
            let mut name = raw_name;
            let mut exact = false;
            let mut prefix: &[u8] = b"";
            let mut second: &[u8] = b"";
            let mut nmatch = 0usize;
            let mut li = 0usize;
            while li < GREP_LONG_OPTS.len() {
                let cand = GREP_LONG_OPTS[li];
                if cand == raw_name {
                    name = cand;
                    exact = true;
                    break;
                }
                if cand.len() > raw_name.len() && cand.starts_with(raw_name) {
                    if nmatch == 0 {
                        prefix = cand;
                    } else if nmatch == 1 {
                        second = cand;
                    }
                    nmatch += 1;
                }
                li += 1;
            }
            if !exact && nmatch == 0 {
                out.write(b"grep: unrecognized option '");
                out.write(a);
                out.write(b"'\n");
                out.write(GREP_USAGE);
                return 2;
            }
            if !exact {
                if nmatch == 1 {
                    name = prefix;
                } else {
                    /* glibc getopt_long accepts a prefix matching multiple
                     * definitions when they are identical aliases. */
                    let color_alias = nmatch == 2
                        && ((prefix == b"color" && second == b"colour")
                            || (prefix == b"colour" && second == b"color"));
                    let fixed_alias = nmatch == 2
                        && ((prefix == b"fixed-regexp" && second == b"fixed-strings")
                            || (prefix == b"fixed-strings" && second == b"fixed-regexp"));
                    if color_alias || fixed_alias {
                        name = if fixed_alias { b"fixed-regexp" } else { prefix };
                    } else {
                        out.write(b"grep: option '");
                        out.write(a);
                        out.write(b"' is ambiguous; possibilities:");
                        let mut ai = 0usize;
                        while ai < GREP_LONG_OPTS.len() {
                            let cand = GREP_LONG_OPTS[ai];
                            if cand.len() > raw_name.len() && cand.starts_with(raw_name) {
                                /* glibc suppresses the secondary nickname for
                                 * the fixed-regexp/fixed-strings pair (but
                                 * lists both color spellings). */
                                let twin_listed = raw_name.len() > 0
                                    && cand == b"fixed-strings"
                                    && prefix == b"fixed-regexp";
                                if !twin_listed {
                                    out.write(b" '--");
                                    out.write(cand);
                                    out.write(b"'");
                                }
                            }
                            ai += 1;
                        }
                        out.write(b"\n");
                        out.write(GREP_USAGE);
                        return 2;
                    }
                }
            }
            let takes_arg = matches!(
                name,
                b"regexp" | b"file" | b"max-count" | b"after-context" | b"before-context"
                    | b"context" | b"group-separator" | b"exclude-from" | b"label"
                    | b"include" | b"exclude" | b"exclude-dir" | b"binary-files"
                    | b"directories" | b"devices"
            ) || matches!(name, b"color" | b"colour");
            if eq.is_some() && !takes_arg {
                out.write(b"grep: option '--");
                out.write(name);
                out.write(b"' doesn't allow an argument\n");
                out.write(GREP_USAGE);
                return 2;
            }
            match name {
                b"ignore-case" => flags.insensitive = true,
                b"no-ignore-case" => flags.insensitive = false,
                b"line-buffered" => {}
                b"help" => want_help = true,
                b"version" => want_version = true,
                b"invert-match" => flags.invert = true,
                b"count" => flags.count = true,
                b"line-number" => flags.number = true,
                b"quiet" | b"silent" => flags.quiet = true,
                b"files-with-matches" => flags.names = true,
                b"files-without-match" => flags.files_without = true,
                b"fixed-strings" | b"fixed-regexp" => flags.pattern_mode = 2,
                b"unix-byte-offsets" => {
                    out.write(b"grep: warning: --unix-byte-offsets (-u) is obsolete\n");
                }
                b"extended-regexp" => flags.pattern_mode = 1,
                b"basic-regexp" => flags.pattern_mode = 0,
                b"perl-regexp" => {
                    out.write(b"grep: option '--perl-regexp' is not supported in nsh\n");
                    return 2;
                }
                b"word-regexp" => flags.word = true,
                b"line-regexp" => flags.whole_line = true,
                b"only-matching" => flags.only = true,
                b"no-filename" => flags.no_filename = true,
                b"with-filename" => flags.with_filename = true,
                b"no-messages" => flags.silent = true,
                b"recursive" | b"dereference-recursive" => flags.directories = 2,
                b"directories" | b"devices" => {
                    let val = match eq {
                        Some(v) => v,
                        None => {
                            if index + 1 >= cmd.argc {
                                out.write(b"grep: option '--");
                                out.write(name);
                                out.write(b"' requires an argument\n");
                                out.write(GREP_USAGE);
                                return 2;
                            }
                            index += 1;
                            cmd.argv[index]
                        }
                    };
                    if name == b"directories" {
                        if val == b"read" {
                            flags.directories = 0;
                        } else if val == b"skip" {
                            flags.directories = 1;
                        } else if val == b"recurse" {
                            flags.directories = 2;
                        } else {
                            out.write(b"grep: invalid argument '");
                            out.write(val);
                            out.write(b"' for '--directories'\nValid arguments are:\n  - 'read'\n  - 'recurse'\n  - 'skip'\n");
                            out.write(GREP_USAGE);
                            return 1;
                        }
                    } else if val != b"read" && val != b"skip" {
                        out.write(b"grep: unknown devices method\n");
                        return 2;
                    }
                }
                b"byte-offset" => flags.byte_offset = true,
                b"null" => flags.null_after_name = true,
                b"null-data" => flags.null_data = true,
                b"initial-tab" => flags.initial_tab = true,
                b"text" => flags.binary_files = 1,
                b"binary" => {
                    if eq.is_some() {
                        out.write(b"grep: option '--binary' doesn't allow an argument\n");
                        out.write(GREP_USAGE);
                        return 2;
                    }
                }
                b"binary-files" => {
                    let val = match eq {
                        Some(v) => v,
                        None => {
                            if index + 1 >= cmd.argc {
                                out.write(b"grep: option '--binary-files' requires an argument\n");
                                out.write(GREP_USAGE);
                                return 2;
                            }
                            index += 1;
                            cmd.argv[index]
                        }
                    };
                    if val == b"binary" {
                        flags.binary_files = 0;
                    } else if val == b"text" {
                        flags.binary_files = 1;
                    } else if val == b"without-match" {
                        flags.binary_files = 2;
                    } else {
                        out.write(b"grep: unknown binary-files type\n");
                        return 2;
                    }
                }
                b"group-separator" => {
                    let val = match eq {
                        Some(v) => v,
                        None => {
                            if index + 1 >= cmd.argc {
                                out.write(b"grep: option '--group-separator' requires an argument\n");
                                out.write(GREP_USAGE);
                                return 2;
                            }
                            index += 1;
                            cmd.argv[index]
                        }
                    };
                    if !grep_gsep_set(val) {
                        out.write(b"grep: group separator too long\n");
                        return 2;
                    }
                    flags.group_sep = 2;
                }
                b"no-group-separator" => flags.group_sep = 1,
                b"exclude-from" => {
                    let val = match eq {
                        Some(v) => v,
                        None => {
                            if index + 1 >= cmd.argc {
                                out.write(b"grep: option '--exclude-from' requires an argument\n");
                                out.write(GREP_USAGE);
                                return 2;
                            }
                            index += 1;
                            cmd.argv[index]
                        }
                    };
                    if !grep_load_exclude_from(
                        shell, val, stdin, &mut filter_globs, &mut filter_include, &mut nfilter,
                        out,
                    ) {
                        return 2;
                    }
                }
                b"label" => {
                    let val = match eq {
                        Some(v) => v,
                        None => {
                            if index + 1 >= cmd.argc {
                                out.write(b"grep: option '--label' requires an argument\n");
                                out.write(GREP_USAGE);
                                return 2;
                            }
                            index += 1;
                            cmd.argv[index]
                        }
                    };
                    stdin_label = val;
                }
                b"color" | b"colour" => {
                    let when = eq.unwrap_or(b"auto");
                    if when == b"always" || when == b"yes" || when == b"force" {
                        flags.color = 1;
                    } else if when == b"never" || when == b"no" || when == b"none" {
                        flags.color = 0;
                    } else if when == b"auto" || when == b"tty" || when == b"if-tty" {
                        flags.color = 2;
                    } else {
                        /* GNU grep prints the help text and succeeds when the
                           optional --color argument is not recognized. */
                        out.write(GREP_HELP);
                        return 0;
                    }
                }
                b"include" | b"exclude" | b"exclude-dir" => {
                    let val = match eq {
                        Some(v) => v,
                        None => {
                            if index + 1 >= cmd.argc {
                                out.write(b"grep: option '--");
                                out.write(name);
                                out.write(b"' requires an argument\n");
                                out.write(GREP_USAGE);
                                return 2;
                            }
                            index += 1;
                            cmd.argv[index]
                        }
                    };
                    if name == b"exclude-dir" {
                        if nexclude_dirs < exclude_dirs.len() {
                            exclude_dirs[nexclude_dirs] = val;
                            nexclude_dirs += 1;
                        }
                    } else {
                        if nfilter >= filter_globs.len() {
                            out.write(b"grep: too many file name patterns\n");
                            return 2;
                        }
                        filter_globs[nfilter] = val;
                        filter_include[nfilter] = name == b"include";
                        nfilter += 1;
                    }
                }
                b"file" => {
                    let val = match eq {
                        Some(v) => v,
                        None => {
                            if index + 1 >= cmd.argc {
                                out.write(b"grep: option '--file' requires an argument\n");
                                out.write(GREP_USAGE);
                                return 2;
                            }
                            index += 1;
                            cmd.argv[index]
                        }
                    };
                    has_pattern_source = true;
                    if !grep_load_pat_source(shell, val, stdin, &mut pats, &mut npats, out) {
                        return 2;
                    }
                }
                b"after-context" | b"before-context" | b"context" => {
                    let val = match eq {
                        Some(v) => v,
                        None => {
                            if index + 1 >= cmd.argc {
                                out.write(b"grep: option '--");
                                out.write(name);
                                out.write(b"' requires an argument\n");
                                out.write(GREP_USAGE);
                                return 2;
                            }
                            index += 1;
                            cmd.argv[index]
                        }
                    };
                    let Some(n) = grep_ctx_num(val, out) else { return 2; };
                    flags.context_set = true;
                    if name == b"after-context" {
                        flags.after = n;
                    } else if name == b"before-context" {
                        flags.before = n;
                    } else {
                        flags.before = n;
                        flags.after = n;
                    }
                }
                b"regexp" => {
                    let val = match eq {
                        Some(v) => v,
                        None => {
                            if index + 1 >= cmd.argc {
                                out.write(b"grep: option '--regexp' requires an argument\n");
                                out.write(GREP_USAGE);
                                return 2;
                            }
                            index += 1;
                            cmd.argv[index]
                        }
                    };
                    has_pattern_source = true;
                    if !grep_add_inline_patterns(val, &mut pats, &mut npats, out) {
                        return 2;
                    }
                }
                b"max-count" => {
                    let val = match eq {
                        Some(v) => v,
                        None => {
                            if index + 1 >= cmd.argc {
                                out.write(b"grep: option '--max-count' requires an argument\n");
                                out.write(GREP_USAGE);
                                return 2;
                            }
                            index += 1;
                            cmd.argv[index]
                        }
                    };
                    match parse_grep_max(val) {
                        Some(n) => flags.max_count = n,
                        None => {
                            out.write(b"grep: invalid max count\n");
                            return 2;
                        }
                    }
                }
                _ => {
                    out.write(b"grep: unrecognized option '");
                    out.write(a);
                    out.write(b"'\n");
                    out.write(GREP_USAGE);
                    return 2;
                }
            }
            index += 1;
            continue;
        }
        if a[1].is_ascii_digit() {
            let mut all_digits = true;
            let mut d = 1usize;
            while d < a.len() {
                if !a[d].is_ascii_digit() {
                    all_digits = false;
                    break;
                }
                d += 1;
            }
            if all_digits {
                let Some(n) = grep_ctx_num(&a[1..], out) else { return 2; };
                flags.before = n;
                flags.after = n;
                flags.context_set = true;
                index += 1;
                continue;
            }
        }
        let mut j = 1usize;
        while j < a.len() {
            let f = a[j];
            match f {
                b'i' | b'y' => flags.insensitive = true,
                b'V' => want_version = true,
                b'b' => flags.byte_offset = true,
                b'Z' => flags.null_after_name = true,
                b'z' => flags.null_data = true,
                b'T' => flags.initial_tab = true,
                b'a' => flags.binary_files = 1,
                b'I' => flags.binary_files = 2,
                b'U' => {}
                b'u' => {
                    out.write(b"grep: warning: --unix-byte-offsets (-u) is obsolete\n");
                }

                b'n' => flags.number = true,
                b'c' => flags.count = true,
                b'v' => flags.invert = true,
                b'q' => flags.quiet = true,
                b'l' => flags.names = true,
                b'E' => flags.pattern_mode = 1,
                b'F' => flags.pattern_mode = 2,
                b'G' => flags.pattern_mode = 0,
                b'P' => {
                    out.write(b"grep: option '-P' is not supported in nsh\n");
                    return 2;
                }
                b'w' => flags.word = true,
                b'x' => flags.whole_line = true,
                b'o' => flags.only = true,
                b'h' => flags.no_filename = true,
                b'H' => flags.with_filename = true,
                b'L' => flags.files_without = true,
                b's' => flags.silent = true,
                b'r' | b'R' => flags.directories = 2,
                b'e' | b'f' | b'm' | b'A' | b'B' | b'C' | b'd' | b'D' => {
                    let val: &[u8] = if j + 1 < a.len() {
                        &a[j + 1..]
                    } else {
                        if index + 1 >= cmd.argc {
                            out.write(b"grep: option requires an argument -- '");
                            out.write(&[f]);
                            out.write(b"'\n");
                            out.write(GREP_USAGE);
                            return 2;
                        }
                        index += 1;
                        cmd.argv[index]
                    };
                    if f == b'e' {
                        has_pattern_source = true;
                        if !grep_add_inline_patterns(val, &mut pats, &mut npats, out) {
                            return 2;
                        }
                    } else if f == b'f' {
                        has_pattern_source = true;
                        if !grep_load_pat_source(shell, val, stdin, &mut pats, &mut npats, out) {
                            return 2;
                        }
                    } else if f == b'm' {
                        match parse_grep_max(val) {
                            Some(n) => flags.max_count = n,
                            None => {
                                out.write(b"grep: invalid max count\n");
                                return 2;
                            }
                        }
                    } else if f == b'd' {
                        if val == b"read" {
                            flags.directories = 0;
                        } else if val == b"skip" {
                            flags.directories = 1;
                        } else if val == b"recurse" {
                            flags.directories = 2;
                        } else {
                            out.write(b"grep: invalid argument '");
                            out.write(val);
                            out.write(b"' for '--directories'\nValid arguments are:\n  - 'read'\n  - 'recurse'\n  - 'skip'\n");
                            out.write(GREP_USAGE);
                            return 1;
                        }
                    } else if f == b'D' {
                        if val != b"read" && val != b"skip" {
                            out.write(b"grep: unknown devices method\n");
                            return 2;
                        }
                    } else {
                        let Some(n) = grep_ctx_num(val, out) else { return 2; };
                        flags.context_set = true;
                        if f == b'A' {
                            flags.after = n;
                        } else if f == b'B' {
                            flags.before = n;
                        } else {
                            flags.before = n;
                            flags.after = n;
                        }
                    }
                    break;
                }
                _ => {
                    out.write(b"grep: invalid option -- '");
                    out.write(&[f]);
                    out.write(b"'\n");
                    out.write(GREP_USAGE);
                    return 2;
                }
            }
            j += 1;
        }
        index += 1;
    }

    if want_version {
        out.write(b"grep (Novus OS nsh) 1.0\n");
        return 0;
    }
    if want_help {
        out.write(GREP_HELP);
        return 0;
    }
    let mut first_file = 0usize;
    if !has_pattern_source {
        if nops == 0 {
            out.write(GREP_USAGE);
            return 2;
        }
        pats[0] = operands[0];
        npats = 1;
        first_file = 1;
    }
    flags.recursive = flags.directories == 2;
    let pats = &pats[..npats];
    grep_ctx_reset_run();
    let implicit_dot = flags.recursive && first_file == nops;
    if implicit_dot {
        if nops >= MAX_ARGS {
            out.write(b"grep: too many operands\n");
            return 2;
        }
        operands[nops] = b".";
        nops += 1;
    }
    let files = &operands[first_file..nops];

    /* -m0 selects nothing: GNU exits before compiling the pattern or
     * opening files, except -L which still lists existing files. */
    if flags.max_count == Some(0) && !flags.files_without {
        return 1;
    }

    if flags.pattern_mode != 2 {
        let extended = flags.pattern_mode == 1;
        let mut i = 0usize;
        while i < npats {
            if !pats[i].is_empty() {
                if let Err(msg) = compile_grep_re(pats[i], extended, grep_re_ptr(i)) {
                    out.write(b"grep: ");
                    out.write(msg.as_bytes());
                    out.write(b"\n");
                    return 2;
                }
            }
            i += 1;
        }
    }

    if files.is_empty() {
        let label = if flags.with_filename { Some(stdin_label) } else { None };
        return grep_stdin_run(stdin, pats, flags, label, stdin_label, out);
    }

    let many = files.len() > 1;
    let show_label = if flags.with_filename {
        true
    } else if flags.no_filename {
        false
    } else {
        many
    };
    let rule_globs = &filter_globs[..nfilter];
    let rule_inc = &filter_include[..nfilter];
    let excdir_slice = &exclude_dirs[..nexclude_dirs];
    let mut run = GrepRun { status: 1, any_err: false };
    for file in files {
        if file == b"-" {
            let label = if show_label { Some(stdin_label) } else { None };
            let rc = grep_stdin_run(stdin, pats, flags, label, stdin_label, out);
            if flags.quiet && rc == 0 {
                return 0;
            }
            if run.status != 0 && rc == 0 {
                run.status = 0;
            }
            continue;
        }
        let mut path = [0; PATH_MAX];
        let n = shell.abs_path(file, &mut path);
        if n == 0 {
            if !flags.silent {
                out.write(b"grep: ");
                out.write(file);
                out.write(b": No such file or directory\n");
            }
            run.any_err = true;
            continue;
        }
        let abs = to_str(&path[..n]);
        if let Some(st) = fs::stat(abs) {
            if st.mode == fs::MODE_DIR {
                if flags.directories == 1 {
                    continue;
                }
                if flags.directories == 2 {
                    if grep_glob_any(grep_basename(file), excdir_slice) {
                        continue;
                    }
                    let shown = if implicit_dot { b"" } else { &file[..] };
                    if grep_walk_dir(
                        shown, &path[..n], pats, flags, rule_globs, rule_inc, excdir_slice, out,
                        &mut run,
                    ) {
                        return 0;
                    }
                    continue;
                }
                if !flags.silent {
                    out.write(b"grep: ");
                    out.write(file);
                    out.write(b": Is a directory\n");
                }
                /* GNU opens the directory, fails on read, then still emits
                 * the per-file -L / -c result for zero selected lines. */
                if !flags.quiet {
                    let color = grep_color_on(flags, out);
                    if flags.files_without && !flags.names {
                        emit_listed_name(file, color, flags.null_after_name, out);
                    } else if flags.count && !flags.files_without && !flags.names {
                        if !grep_count_suppressed(pats, flags) {
                            if show_label {
                                emit_count_label(file, color, flags.null_after_name, out);
                            }
                            emit_num(out, 0);
                            out.write(b"\n");
                        }
                    }
                }
                run.any_err = true;
                continue;
            }
        }
        if !grep_file_included(grep_basename(file), rule_globs, rule_inc) {
            continue;
        }
        let label = if show_label { Some(*file) } else { None };
        if grep_one_file(abs, file, label, pats, flags, out, &mut run) {
            return 0;
        }
    }
    if run.any_err { 2 } else { run.status }
}

/// `-name` / `-iname` matching is the shell's own glob matcher, so `find`
/// accepts exactly the syntax the command line does (`*`, `?`, `[…]`,
/// `[!…]`). It used to carry a second, byte-at-a-time copy of the matcher
/// that knew nothing about bracket sets and stepped `?` over one byte, so
/// `find . -name '*.rs'` and `ls *.rs` disagreed on names and `-name '?.txt'`
/// never matched a Chinese file name.
fn name_matches(name: &[u8], pattern: &[u8], insensitive: bool) -> bool {
    super::path::glob_match_ci(pattern, name, insensitive)
}

struct FindOpts<'a> {
    pattern: Option<&'a [u8]>,
    insensitive: bool,
    name_invert: bool,
    path_pattern: Option<&'a [u8]>,
    path_insensitive: bool,
    path_invert: bool,
    kind: Option<u16>,
    kind_invert: bool,
    empty: bool,
    empty_invert: bool,
    size_set: bool,
    size_n: u64,
    size_unit: u64,
    size_cmp: u8,
    size_invert: bool,
    mindepth: Option<usize>,
    maxdepth: Option<usize>,
    root_disp: &'a [u8],
    action_len: usize,
    actions: [u8; 16],
    printf_fmt: Option<&'a [u8]>,
    exec_set: bool,
    exec_plus: bool,
    exec_argc: usize,
    exec_argv: [&'a [u8]; MAX_ARGS],
}

/// True when `abs` names an empty file or a directory with no entries other
/// than `.` and `..`. `find -empty` uses this for both kinds of node.
fn find_is_empty(abs: &[u8], mode: u16) -> bool {
    if mode != fs::MODE_DIR {
        return fs::stat(to_str(abs)).map_or(false, |st| st.size == 0);
    }
    let mut index = 0usize;
    loop {
        match dir_entry_at(to_str(abs), index) {
            DirPick::Entry(entry) => {
                let n = &entry.name[..entry.name_len];
                if !n.is_empty() && n != b"." && n != b".." {
                    return false;
                }
                index += 1;
            }
            DirPick::End => return true,
            _ => return false,
        }
    }
}

fn find_exec_plain(arg: &[u8]) -> bool {
    !arg.is_empty() && arg.iter().all(|&c| {
        c.is_ascii_alphanumeric()
            || matches!(c, b'_' | b'/' | b'.' | b':' | b'=' | b'+' | b'-' | b',' | b'@' | b'%')
    })
}

fn find_put_quoted(line: &mut [u8], n: &mut usize, arg: &[u8]) -> bool {
    if find_exec_plain(arg) {
        if *n + arg.len() > line.len() { return false; }
        line[*n..*n + arg.len()].copy_from_slice(arg);
        *n += arg.len();
        return true;
    }
    let mut need = 2usize;
    for &c in arg { need += if c == b'\'' { 4 } else { 1 }; }
    if *n + need > line.len() { return false; }
    line[*n] = b'\'';
    *n += 1;
    for &c in arg {
        if c == b'\'' {
            line[*n..*n + 4].copy_from_slice(b"'\\''");
            *n += 4;
        } else {
            line[*n] = c;
            *n += 1;
        }
    }
    line[*n] = b'\'';
    *n += 1;
    true
}

fn find_exec_subst(arg: &[u8], disp: &[u8], buf: &mut [u8; PATH_MAX + 64]) -> Option<usize> {
    let mut n = 0usize;
    let mut i = 0usize;
    while i < arg.len() {
        if i + 1 < arg.len() && arg[i] == b'{' && arg[i + 1] == b'}' {
            if n + disp.len() > buf.len() { return None; }
            buf[n..n + disp.len()].copy_from_slice(disp);
            n += disp.len();
            i += 2;
        } else {
            if n >= buf.len() { return None; }
            buf[n] = arg[i];
            n += 1;
            i += 1;
        }
    }
    Some(n)
}

struct FindExecState {
    failed: bool,
    quit: bool,
    batch_count: usize,
    batch_len: usize,
    batch: [u8; 2048],
}

fn find_exec_run_line(shell: &mut Shell, line: &[u8], state: &mut FindExecState,
                      out: &mut dyn Sink, stdin: &mut Stdin) {
    if line.is_empty() {
        state.failed = true;
        return;
    }
    let rc = shell.run_env_command(line, out, stdin);
    if rc != 0 {
        state.failed = true;
    }
}

fn find_exec_one(opts: &FindOpts, disp: &[u8], shell: &mut Shell, state: &mut FindExecState,
                 out: &mut dyn Sink, stdin: &mut Stdin) {
    let mut line = [0u8; 2048];
    let mut n = 0usize;
    let mut ok = true;
    for ai in 0..opts.exec_argc {
        if ai > 0 {
            if n >= line.len() { ok = false; break; }
            line[n] = b' ';
            n += 1;
        }
        let mut sub = [0u8; PATH_MAX + 64];
        let Some(sl) = find_exec_subst(opts.exec_argv[ai], disp, &mut sub) else {
            ok = false;
            break;
        };
        if !find_put_quoted(&mut line, &mut n, &sub[..sl]) {
            ok = false;
            break;
        }
    }
    if !ok {
        out.write(b"find: -exec command too long\n");
        state.failed = true;
        return;
    }
    find_exec_run_line(shell, &line[..n], state, out, stdin);
}

fn find_exec_flush_plus(opts: &FindOpts, shell: &mut Shell, state: &mut FindExecState,
                        out: &mut dyn Sink, stdin: &mut Stdin) {
    if state.batch_count == 0 {
        return;
    }
    let mut line = [0u8; 2048];
    let mut n = 0usize;
    let mut ok = true;
    for ai in 0..opts.exec_argc {
        let arg = opts.exec_argv[ai];
        if ai > 0 {
            if n >= line.len() { ok = false; break; }
            line[n] = b' ';
            n += 1;
        }
        if arg == b"{}" {
            let mut pos = 0usize;
            let mut first = true;
            while pos < state.batch_len {
                let mut end = pos;
                while end < state.batch_len && state.batch[end] != 0 { end += 1; }
                if !first {
                    if n >= line.len() { ok = false; break; }
                    line[n] = b' ';
                    n += 1;
                }
                if !find_put_quoted(&mut line, &mut n, &state.batch[pos..end]) {
                    ok = false;
                    break;
                }
                first = false;
                pos = end + 1;
            }
            if !ok { break; }
        } else {
            /* In the + form GNU replaces {} only as a standalone argument;
             * ordinary arguments are passed through verbatim. */
            if !find_put_quoted(&mut line, &mut n, arg) {
                ok = false;
                break;
            }
        }
    }
    if !ok {
        out.write(b"find: -exec command too long\n");
        state.failed = true;
    } else {
        find_exec_run_line(shell, &line[..n], state, out, stdin);
    }
    state.batch_count = 0;
    state.batch_len = 0;
}

fn find_exec_add_batch(opts: &FindOpts, disp: &[u8], shell: &mut Shell,
                       state: &mut FindExecState, out: &mut dyn Sink, stdin: &mut Stdin) {
    if disp.len() + 1 > state.batch.len() {
        state.failed = true;
        return;
    }
    if state.batch_count >= 8 || state.batch_len + disp.len() + 1 > 1024 {
        find_exec_flush_plus(opts, shell, state, out, stdin);
    }
    if state.batch_len + disp.len() + 1 > state.batch.len() {
        state.failed = true;
        return;
    }
    state.batch[state.batch_len..state.batch_len + disp.len()].copy_from_slice(disp);
    state.batch_len += disp.len();
    state.batch[state.batch_len] = 0;
    state.batch_len += 1;
    state.batch_count += 1;
}

fn fputc(out: &mut dyn Sink, c: u8) {
    out.write(&[c]);
}

fn fput_dec(out: &mut dyn Sink, mut v: u64) {
    let mut tmp = [0u8; 20];
    let mut n = 0usize;
    if v == 0 { fputc(out, b'0'); return; }
    while v > 0 {
        tmp[n] = b'0' + (v % 10) as u8;
        n += 1;
        v /= 10;
    }
    while n > 0 {
        n -= 1;
        fputc(out, tmp[n]);
    }
}

/* -printf format subset. Supported directives: %p path as walked, %f basename,
 * %h parent directory, %H starting point, %P path relative to the starting
 * point, %s size in bytes, %y file type (f/d), %d depth, %% literal percent.
 * Escapes: \\n \\t \\0 \\\\ \\a \\b \\f \\r \\v \\c (stop output).
 * Unknown directives are printed verbatim instead of being dropped. */
fn find_basename(disp: &[u8]) -> &[u8] {
    let mut end = disp.len();
    while end > 1 && disp[end - 1] == b'/' {
        end -= 1;
    }
    let d = &disp[..end];
    match d.iter().rposition(|&b| b == b'/') {
        Some(0) => {
            if end == 1 { d } else { &d[1..] }
        }
        Some(pos) => &d[pos + 1..],
        None => d,
    }
}

fn find_printf(fmt: &[u8], opts: &FindOpts, abs: &[u8], disp: &[u8], _name: &[u8],
               mode: u16, depth: usize, out: &mut dyn Sink) {
    let mut i = 0usize;
    while i < fmt.len() {
        let c = fmt[i];
        if c == b'\\' {
            i += 1;
            if i >= fmt.len() {
                fputc(out, b'\\');
                break;
            }
            match fmt[i] {
                b'n' => fputc(out, b'\n'),
                b't' => fputc(out, b'\t'),
                b'0' => fputc(out, 0),
                b'\\' => fputc(out, b'\\'),
                b'a' => fputc(out, 7),
                b'b' => fputc(out, 8),
                b'f' => fputc(out, 12),
                b'r' => fputc(out, b'\r'),
                b'v' => fputc(out, 11),
                b'c' => return,
                other => { fputc(out, b'\\'); fputc(out, other); }
            }
            i += 1;
            continue;
        }
        if c == b'%' {
            i += 1;
            if i >= fmt.len() {
                fputc(out, b'%');
                break;
            }
            match fmt[i] {
                b'%' => fputc(out, b'%'),
                b'p' => out.write(disp),
                b'f' => out.write(find_basename(disp)),
                b'H' => out.write(opts.root_disp),
                b'P' => {
                    if disp.len() >= opts.root_disp.len() && disp.starts_with(opts.root_disp) {
                        let mut rest = &disp[opts.root_disp.len()..];
                        while rest.first() == Some(&b'/') {
                            rest = &rest[1..];
                        }
                        out.write(rest);
                    } else {
                        out.write(disp);
                    }
                }
                b'h' => {
                    match disp.iter().rposition(|&b| b == b'/') {
                        Some(0) => fputc(out, b'/'),
                        Some(pos) => out.write(&disp[..pos]),
                        None => fputc(out, b'.'),
                    }
                }
                b's' => {
                    let sz = if mode == fs::MODE_DIR {
                        0u64
                    } else {
                        fs::stat(to_str(abs)).map_or(0, |st| st.size)
                    };
                    fput_dec(out, sz);
                }
                b'y' => fputc(out, if mode == fs::MODE_DIR { b'd' } else { b'f' }),
                b'd' => fput_dec(out, depth as u64),
                other => { fputc(out, b'%'); fputc(out, other); }
            }
            i += 1;
            continue;
        }
        fputc(out, c);
        i += 1;
    }
}

impl FindOpts<'_> {
    fn emit(&self, abs: &[u8], disp: &[u8], name: &[u8], mode: u16, depth: usize,
            shell: &mut Shell, state: &mut FindExecState,
            out: &mut dyn Sink, stdin: &mut Stdin) {
        if state.quit {
            return;
        }
        if let Some(max) = self.maxdepth {
            if depth > max {
                return;
            }
        }
        if let Some(min) = self.mindepth {
            if depth < min {
                return;
            }
        }
        if let Some(kind) = self.kind {
            if (kind == mode) == self.kind_invert {
                return;
            }
        }
        if let Some(pat) = self.pattern {
            if name_matches(name, pat, self.insensitive) == self.name_invert {
                return;
            }
        }
        if let Some(pat) = self.path_pattern {
            if name_matches(disp, pat, self.path_insensitive) == self.path_invert {
                return;
            }
        }
        if self.empty {
            if find_is_empty(abs, mode) == self.empty_invert {
                return;
            }
        }
        if self.size_set {
            /* VFS reports directory st_size as 0; regular file sizes are the
             * byte count, so -size is exact for files and follows that same
             * counter for directories. GNU's default unit is 512-byte blocks,
             * rounded up per file. */
            let bytes = if mode == fs::MODE_DIR {
                0u64
            } else {
                fs::stat(to_str(abs)).map_or(0, |st| st.size)
            };
            let units = if bytes == 0 { 0 } else { (bytes + self.size_unit - 1) / self.size_unit };
            let hit = match self.size_cmp {
                0 => units == self.size_n,
                1 => units > self.size_n,
                _ => units < self.size_n,
            };
            if hit == self.size_invert {
                return;
            }
        }
        if self.action_len == 0 {
            /* No action predicate: printing the path is find's default. */
            out.write(disp);
            fputc(out, b'\n');
            return;
        }
        for ai in 0..self.action_len {
            match self.actions[ai] {
                1 => { out.write(disp); fputc(out, b'\n'); }
                4 => { out.write(disp); fputc(out, 0); }
                2 => {
                    if let Some(fmt) = self.printf_fmt {
                        find_printf(fmt, self, abs, disp, name, mode, depth, out);
                    }
                }
                3 => {
                    if self.exec_set {
                        if self.exec_plus {
                            find_exec_add_batch(self, disp, shell, state, out, stdin);
                        } else {
                            find_exec_one(self, disp, shell, state, out, stdin);
                        }
                    }
                }
                5 => { state.quit = true; break; }
                _ => {}
            }
            if state.quit { break; }
        }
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
    disp: &[u8],
    name: &[u8],
    opts: &FindOpts,
    depth: usize,
    shell: &mut Shell,
    state: &mut FindExecState,
    out: &mut dyn Sink,
    stdin: &mut Stdin,
) -> bool {
    opts.emit(path, disp, name, fs::MODE_DIR, depth, shell, state, out, stdin);
    if state.quit {
        return true;
    }
    if !opts.descends(depth) {
        return true;
    }
    let mut ok = true;
    let mut index = 0usize;
    loop {
        if state.quit { break; }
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
        let dsep = usize::from(!disp.ends_with(b"/"));
        let dstart = disp.len() + dsep;
        let dend = dstart + name.len();
        if end >= PATH_MAX - 1 || dend >= PATH_MAX - 1 {
            out.write(b"find: path too long under ");
            out.write(disp);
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
        let mut cdisp = [0; PATH_MAX];
        cdisp[..disp.len()].copy_from_slice(disp);
        if dsep != 0 {
            cdisp[disp.len()] = b'/';
        }
        cdisp[dstart..dend].copy_from_slice(name);
        if entry.mode == fs::MODE_DIR {
            ok &= find_dir(&child[..end], &cdisp[..dend], name, opts, depth + 1,
                           shell, state, out, stdin);
        } else {
            opts.emit(&child[..end], &cdisp[..dend], name, entry.mode, depth + 1,
                      shell, state, out, stdin);
        }
        if state.quit { break; }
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

/// Parse the operand of `-size`: `[+|-]N[bcwkMG]`. Returns
/// (cmp, n, unit) where cmp is 0 for exact, 1 for greater, 2 for less.
fn parse_find_size(b: &[u8]) -> Option<(u8, u64, u64)> {
    if b.is_empty() { return None; }
    let mut i = 0usize;
    let cmp = if b[0] == b'+' { i = 1; 1u8 }
        else if b[0] == b'-' { i = 1; 2u8 }
        else { 0u8 };
    let start = i;
    let mut v: u64 = 0;
    while i < b.len() && b[i].is_ascii_digit() {
        v = v.checked_mul(10)?.checked_add((b[i] - b'0') as u64)?;
        i += 1;
    }
    if i == start { return None; }
    let unit = if i == b.len() {
        512u64
    } else if i + 1 == b.len() {
        match b[i] {
            b'b' => 512,
            b'c' => 1,
            b'w' => 2,
            b'k' => 1024,
            b'M' => 1024 * 1024,
            b'G' => 1024 * 1024 * 1024,
            _ => return None,
        }
    } else {
        return None;
    };
    Some((cmp, v, unit))
}

pub(super) fn cmd_find(shell: &mut Shell, cmd: &Cmd, stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    /* Three shapes are accepted, the first two because they are what people
     * type out of muscle memory from GNU find:
     *
     *   find <directory> <name pattern>
     *   find <directory> (-name|-iname) <name pattern>
     *   find <directory>                 (everything under it)
     *
     * Plus the predicates that turn the walk into an enumeration: `-type f|d`,
     * `-name`/`-iname`, `-path`/`-ipath`, `-maxdepth N`, `-mindepth N`,
     * `-empty`, `-print`, `-print0` and `-not`/`!` in front of a predicate.
     * Predicates and the starting path may appear in any order, `--` ends the
     * predicates, and an unknown predicate is an error instead of a pattern
     * that matches nothing. */
    const USAGE: &[u8] = b"usage: find [path] [-name|-iname pattern] [-path|-ipath pattern] [-type f|d] [-size [+|-]N[cwbkMG]] [-maxdepth N] [-mindepth N] [-empty] [-print0] [-quit] [-printf FORMAT] [-exec CMD ... ;|+] [{!|-not} PREDICATE]\n";
    let mut starts: [&[u8]; MAX_ARGS] = [b""; MAX_ARGS];
    let mut nstarts = 0usize;
    let mut pattern: Option<&[u8]> = None;
    let mut insensitive = false;
    let mut name_invert = false;
    let mut path_pattern: Option<&[u8]> = None;
    let mut path_insensitive = false;
    let mut path_invert = false;
    let mut kind: Option<u16> = None;
    let mut kind_invert = false;
    let mut empty = false;
    let mut empty_invert = false;
    let mut mindepth: Option<usize> = None;
    let mut maxdepth: Option<usize> = None;
    let mut size_set = false;
    let mut size_n = 0u64;
    let mut size_unit = 512u64;
    let mut size_cmp = 0u8;
    let mut size_invert = false;
    let mut action_len = 0usize;
    let mut actions = [0u8; 16];
    let mut printf_fmt: Option<&[u8]> = None;
    let mut exec_set = false;
    let mut exec_plus = false;
    let mut exec_argc = 0usize;
    let mut exec_argv: [&[u8]; MAX_ARGS] = [&[]; MAX_ARGS];
    let mut negate = false;
    let mut k = 1usize;
    let mut operands_only = false;
    while k < cmd.argc {
        let a = cmd.argv[k];
        k += 1;
        if !operands_only && a == b"--" {
            operands_only = true;
            continue;
        }
        if !operands_only && a == b"--help" {
            out.write(USAGE);
            out.write(b"  -name PATTERN  match basename; -type f|d; -maxdepth N; -print; -exec CMD ...\\;\n");
            return 0;
        }
        if !operands_only && a == b"--version" {
            out.write(b"find (Novus OS nsh) 1.0\n");
            return 0;
        }
        if !operands_only && (a == b"-not" || a == b"!") {
            negate = !negate;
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
                    pattern = Some(v);
                    insensitive = a == b"-iname";
                    name_invert = negate;
                }
                b"-path" | b"-ipath" => {
                    let Some(v) = take_arg(cmd, &mut k) else {
                        out.write(b"find: missing argument to '");
                        out.write(a);
                        out.write(b"'\n");
                        out.write(USAGE);
                        return 2;
                    };
                    path_pattern = Some(v);
                    path_insensitive = a == b"-ipath";
                    path_invert = negate;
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
                    kind_invert = negate;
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
                b"-mindepth" => {
                    let Some(v) = take_arg(cmd, &mut k) else {
                        out.write(b"find: missing argument to '-mindepth'\n");
                        out.write(USAGE);
                        return 2;
                    };
                    mindepth = match parse_depth(v) {
                        Some(n) => Some(n),
                        None => {
                            out.write(b"find: invalid argument to -mindepth: '");
                            out.write(v);
                            out.write(b"'\n");
                            out.write(USAGE);
                            return 2;
                        }
                    };
                }
                b"-empty" => {
                    empty = true;
                    empty_invert = negate;
                }
                b"-size" => {
                    let Some(v) = take_arg(cmd, &mut k) else {
                        out.write(b"find: missing argument to '-size'\n");
                        out.write(USAGE);
                        return 2;
                    };
                    match parse_find_size(v) {
                        Some((cmp, n, unit)) => {
                            size_set = true;
                            size_cmp = cmp;
                            size_n = n;
                            size_unit = unit;
                            size_invert = negate;
                        }
                        None => {
                            out.write(b"find: invalid argument to -size: '");
                            out.write(v);
                            out.write(b"'\n");
                            out.write(USAGE);
                            return 2;
                        }
                    }
                }
                /* `-print` is the default action of GNU find; accepting it keeps
                 * the common `find . -type f -print` from failing. `-print0`
                 * switches the terminator to NUL for xargs -0 pipelines. */
                b"-exec" => {
                    let start_idx = k;
                    let mut j = k;
                    let mut term_found = false;
                    let mut plus = false;
                    while j < cmd.argc {
                        if cmd.argv[j] == b";" {
                            term_found = true;
                            break;
                        }
                        if cmd.argv[j] == b"+" {
                            term_found = true;
                            plus = true;
                            break;
                        }
                        j += 1;
                    }
                    if !term_found || j == start_idx {
                        out.write(b"find: missing argument to '-exec'\n");
                        out.write(USAGE);
                        return 2;
                    }
                    if action_len >= actions.len() {
                        out.write(b"find: too many actions\n");
                        return 2;
                    }
                    actions[action_len] = 3;
                    action_len += 1;
                    exec_set = true;
                    exec_plus = plus;
                    exec_argc = j - start_idx;
                    if exec_argc > MAX_ARGS { exec_argc = MAX_ARGS; }
                    for ai in 0..exec_argc {
                        exec_argv[ai] = cmd.argv[start_idx + ai];
                    }
                    k = j + 1;
                }
                b"-print" => {
                    if action_len >= actions.len() {
                        out.write(b"find: too many actions\n");
                        return 2;
                    }
                    actions[action_len] = 1;
                    action_len += 1;
                }
                b"-quit" => {
                    if action_len >= actions.len() {
                        out.write(b"find: too many actions\n");
                        return 2;
                    }
                    actions[action_len] = 5;
                    action_len += 1;
                }
                b"-print0" => {
                    if action_len >= actions.len() {
                        out.write(b"find: too many actions\n");
                        return 2;
                    }
                    actions[action_len] = 4;
                    action_len += 1;
                }
                b"-printf" => {
                    let Some(v) = take_arg(cmd, &mut k) else {
                        out.write(b"find: missing argument to '-printf'\n");
                        out.write(USAGE);
                        return 2;
                    };
                    if action_len >= actions.len() {
                        out.write(b"find: too many actions\n");
                        return 2;
                    }
                    actions[action_len] = 2;
                    action_len += 1;
                    printf_fmt = Some(v);
                }
                _ => {
                    out.write(b"find: unknown predicate '");
                    out.write(a);
                    out.write(b"'\n");
                    out.write(USAGE);
                    return 2;
                }
            }
            negate = false;
            continue;
        }
        if nstarts < MAX_ARGS {
            starts[nstarts] = a;
            nstarts += 1;
        }
    }
    if nstarts == 0 {
        starts[0] = b".";
        nstarts = 1;
    }
    let mut opts = FindOpts {
        pattern, insensitive, name_invert,
        path_pattern, path_insensitive, path_invert,
        kind, kind_invert,
        empty, empty_invert,
        size_set, size_n, size_unit, size_cmp, size_invert,
        mindepth, maxdepth,
        root_disp: starts[0],
        action_len, actions, printf_fmt,
        exec_set, exec_plus, exec_argc, exec_argv,
    };
    let mut exec_state = FindExecState { failed: false, quit: false, batch_count: 0, batch_len: 0, batch: [0u8; 2048] };
    let mut status = 0i32;
    let mut walk_ok = true;
    for si in 0..nstarts {
        let start = starts[si];
        opts.root_disp = start;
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
            status = 2;
            continue;
        };
        let name = if path == b"/" { path } else { path.rsplit(|&b| b == b'/').next().unwrap_or(path) };
        /* A plain file is a legal starting point - `find <file> <pattern>` answers
         * whether that one name matches. The walker only knows how to open
         * directories, so a regular file used to come back as "cannot open" with
         * status 1, which reads as a broken file system rather than a filter that
         * did not match. */
        if st.mode != fs::MODE_DIR {
            opts.emit(path, start, name, st.mode, 0, shell, &mut exec_state, out, stdin);
        } else {
            walk_ok &= find_dir(path, start, name, &opts, 0, shell, &mut exec_state, out, stdin);
        }
        if exec_state.quit { break; }
    }
    find_exec_flush_plus(&opts, shell, &mut exec_state, out, stdin);
    if status != 0 { status } else if walk_ok && !exec_state.failed { 0 } else { 1 }
}
