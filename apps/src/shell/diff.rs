//! `diff`: compare files line by line (GNU diffutils 3.8 subset).
//! `sdiff`: side-by-side comparison sharing the same comparison core and
//! output layout rules as GNU sdiff 3.8 (without `-o` interactive merge and
//! `-I` regexp line filtering).
//!
//! Implemented output formats: the default normal diff, `-q/--brief`,
//! `-s/--report-identical-files`, unified (`-u`, `-U NUM`, `--unified`),
//! context (`-c`, `-C NUM`, `--context`), ed (`-e`) and RCS (`-n`) scripts.
//! Options: `--label`, `-r/--recursive` directory comparison, `-N/--new-file`,
//! `--unidirectional-new-file`, `-x/--exclude`, `-X/--exclude-from`,
//! `-S/--starting-file`, `-a/--text`, `--strip-trailing-cr`, `-i`, `-E`, `-Z`,
//! `-b`, `-w`, `-B`, `--minimal`, `--help` and `--version`.
//!
//! Files are loaded into fixed 128 KiB arenas and split into at most 4096
//! lines each.  The edit script is found with Myers' O(ND) algorithm in
//! divide-and-conquer linear space, so there is no heap use and no quadratic
//! memory cost.  Directory recursion has a fixed depth (4) and per-directory
//! entry cap (512); exceeding a fixed limit is diagnosed rather than silently
//! truncated.  The VFS stat record carries no mtime, so unified/context headers
//! show the current nsh clock (the same fallback GNU uses for standard input)
//! unless `--label` is given.

use core::cell::UnsafeCell;
use super::{to_str, Cmd, Sink, Shell, Stdin, PATH_MAX};
use super::wcwidth::width as wcwidth;
use crate::fs;

const DIFF_URL: &str = "diff";
const DIFF_TRY: &[u8] = b"Try 'diff --help' for more information.\n";
const DIFF_HELP: &[u8] = b"Usage: diff [OPTION]... FILES\nCompare FILES line by line.\n\nMandatory arguments to long options are mandatory for short options too.\n      --normal                  output a normal diff (the default)\n  -q, --brief                   report only when files differ\n  -s, --report-identical-files  report when two files are the same\n  -c, -C NUM, --context[=NUM]   output NUM (default 3) lines of copied context\n  -u, -U NUM, --unified[=NUM]   output NUM (default 3) lines of unified context\n  -e, --ed                      output an ed script\n  -n, --rcs                     output an RCS format diff\n  -y, --side-by-side            output in two columns\n  -W, --width=NUM               output at most NUM (default 130) print columns\n      --left-column             output only the left column of common lines\n      --suppress-common-lines   do not output common lines\n\n  -p, --show-c-function         show which C function each change is in\n  -F, --show-function-line=RE   show the most recent line matching RE\n      --label LABEL             use LABEL instead of file name and timestamp\n                                  (can be repeated)\n\n  -t, --expand-tabs             expand tabs to spaces in output\n  -T, --initial-tab             make tabs line up by prepending a tab\n      --tabsize=NUM             tab stops every NUM (default 8) print columns\n      --suppress-blank-empty    suppress space or tab before empty output lines\n  -l, --paginate                pass output through 'pr' to paginate it\n\n  -r, --recursive                 recursively compare any subdirectories found\n      --no-dereference            don't follow symbolic links\n  -N, --new-file                  treat absent files as empty\n      --unidirectional-new-file   treat absent first files as empty\n      --ignore-file-name-case     ignore case when comparing file names\n      --no-ignore-file-name-case  consider case when comparing file names\n  -x, --exclude=PAT               exclude files that match PAT\n  -X, --exclude-from=FILE         exclude files that match any pattern in FILE\n  -S, --starting-file=FILE        start with FILE when comparing directories\n      --from-file=FILE1           compare FILE1 to all operands;\n                                    FILE1 can be a directory\n      --to-file=FILE2             compare all operands to FILE2;\n                                    FILE2 can be a directory\n\n  -i, --ignore-case               ignore case differences in file contents\n  -E, --ignore-tab-expansion      ignore changes due to tab expansion\n  -Z, --ignore-trailing-space     ignore white space at line end\n  -b, --ignore-space-change       ignore changes in the amount of white space\n  -w, --ignore-all-space          ignore all white space\n  -B, --ignore-blank-lines        ignore changes where lines are all blank\n  -I, --ignore-matching-lines=RE  ignore changes where all lines match RE\n\n  -a, --text                      treat all files as text\n      --strip-trailing-cr         strip trailing carriage return on input\n\n  -D, --ifdef=NAME                output merged file with '#ifdef NAME' diffs\n      --GTYPE-group-format=GFMT   format GTYPE input groups with GFMT\n      --line-format=LFMT          format all input lines with LFMT\n      --LTYPE-line-format=LFMT    format LTYPE input lines with LFMT\n    These format options provide fine-grained control over the output\n      of diff, generalizing -D/--ifdef.\n    LTYPE is 'old', 'new', or 'unchanged'.  GTYPE is LTYPE or 'changed'.\n    GFMT (only) may contain:\n      %<  lines from FILE1\n      %>  lines from FILE2\n      %=  lines common to FILE1 and FILE2\n      %[-][WIDTH][.[PREC]]{doxX}LETTER  printf-style spec for LETTER\n        LETTERs are as follows for new group, lower case for old group:\n          F  first line number\n          L  last line number\n          N  number of lines = L-F+1\n          E  F-1\n          M  L+1\n      %(A=B?T:E)  if A equals B then T else E\n    LFMT (only) may contain:\n      %L  contents of line\n      %l  contents of line, excluding any trailing newline\n      %[-][WIDTH][.[PREC]]{doxX}n  printf-style spec for input line number\n    Both GFMT and LFMT may contain:\n      %%  %\n      %c'C'  the single character C\n      %c'\\OOO'  the character with octal code OOO\n      C    the character C (other characters represent themselves)\n\n  -d, --minimal            try hard to find a smaller set of changes\n      --horizon-lines=NUM  keep NUM lines of the common prefix and suffix\n      --speed-large-files  assume large files and many scattered small changes\n      --color[=WHEN]       color output; WHEN is 'never', 'always', or 'auto';\n                             plain --color means --color='auto'\n      --palette=PALETTE    the colors to use when --color is active; PALETTE is\n                             a colon-separated list of terminfo capabilities\n\n      --help               display this help and exit\n  -v, --version            output version information and exit\n\nFILES are 'FILE1 FILE2' or 'DIR1 DIR2' or 'DIR FILE' or 'FILE DIR'.\nIf --from-file or --to-file is given, there are no restrictions on FILE(s).\nIf a FILE is '-', read standard input.\nExit status is 0 if inputs are the same, 1 if different, 2 if trouble.\n\nReport bugs to: bug-diffutils@gnu.org\nGNU diffutils home page: <https://www.gnu.org/software/diffutils/>\nGeneral help using GNU software: <https://www.gnu.org/gethelp/>\n";

const SDIFF_HELP: &[u8] = br#"Usage: sdiff [OPTION]... FILE1 FILE2
Side-by-side merge of differences between FILE1 and FILE2.

Mandatory arguments to long options are mandatory for short options too.
  -o, --output=FILE            operate interactively, sending output to FILE

  -i, --ignore-case            consider upper- and lower-case to be the same
  -E, --ignore-tab-expansion   ignore changes due to tab expansion
  -Z, --ignore-trailing-space  ignore white space at line end
  -b, --ignore-space-change    ignore changes in the amount of white space
  -W, --ignore-all-space       ignore all white space
  -B, --ignore-blank-lines     ignore changes whose lines are all blank
  -I, --ignore-matching-lines=RE  ignore changes all whose lines match RE
      --strip-trailing-cr      strip trailing carriage return on input
  -a, --text                   treat all files as text

  -w, --width=NUM              output at most NUM (default 130) print columns
  -l, --left-column            output only the left column of common lines
  -s, --suppress-common-lines  do not output common lines

  -t, --expand-tabs            expand tabs to spaces in output
      --tabsize=NUM            tab stops at every NUM (default 8) print columns

  -d, --minimal                try hard to find a smaller set of changes
  -H, --speed-large-files      assume large files, many scattered small changes
      --diff-program=PROGRAM   use PROGRAM to compare files

      --help                   display this help and exit
  -v, --version                output version information and exit

If a FILE is '-', read standard input.
Exit status is 0 if inputs are the same, 1 if different, 2 if trouble.

Report bugs to: bug-diffutils@gnu.org
GNU diffutils home page: <https://www.gnu.org/software/diffutils/>
General help using GNU software: <https://www.gnu.org/gethelp/>
"#;

const FILE_CAP: usize = 128 * 1024;
const MAX_LINES: usize = 4096;
const MAX_BLOCKS: usize = 2 * MAX_LINES + 8;
const V_LEN: usize = 2 * MAX_LINES + 16;
const DIR_DEPTH: usize = 4;
const DIR_MAX: usize = 512;
const DIR_ARENA: usize = 32 * 1024;
const MAX_EXCLUDES: usize = 32;
const MAX_DISP: usize = 32;

#[derive(Clone, Copy)]
struct Line {
    off: u32,
    len: u32,
    nl: bool,
}

#[derive(Clone, Copy)]
struct BufInfo {
    len: usize,
    nlines: usize,
    binary: bool,
}

#[derive(Clone, Copy)]
struct Block {
    /* 0 = equal, 1 = change (old and/or new lines) */
    kind: u8,
    alen: u32,
    blen: u32,
}

struct Store {
    a_data: UnsafeCell<[u8; FILE_CAP]>,
    b_data: UnsafeCell<[u8; FILE_CAP]>,
    a_lines: UnsafeCell<[Line; MAX_LINES]>,
    b_lines: UnsafeCell<[Line; MAX_LINES]>,
    blocks: UnsafeCell<[Block; MAX_BLOCKS]>,
    v1: UnsafeCell<[i32; V_LEN]>,
    v2: UnsafeCell<[i32; V_LEN]>,
    nblocks: UnsafeCell<usize>,
    ovf: UnsafeCell<bool>,
    chg0: UnsafeCell<[u8; MAX_LINES + 2]>,
    chg1: UnsafeCell<[u8; MAX_LINES + 2]>,
    eqid0: UnsafeCell<[u16; MAX_LINES]>,
    eqid1: UnsafeCell<[u16; MAX_LINES]>,
    seq0: UnsafeCell<[u16; MAX_LINES]>,
    seq1: UnsafeCell<[u16; MAX_LINES]>,
    real0: UnsafeCell<[u16; MAX_LINES]>,
    real1: UnsafeCell<[u16; MAX_LINES]>,
    disc0: UnsafeCell<[u8; MAX_LINES]>,
    disc1: UnsafeCell<[u8; MAX_LINES]>,
    ehash: UnsafeCell<[u16; 16384]>,
    ecount0: UnsafeCell<[u16; MAX_LINES * 2 + 2]>,
    ecount1: UnsafeCell<[u16; MAX_LINES * 2 + 2]>,
    erep: UnsafeCell<[u16; MAX_LINES * 2 + 2]>,
    stk_x0: UnsafeCell<[u16; 16384]>,
    stk_x1: UnsafeCell<[u16; 16384]>,
    stk_y0: UnsafeCell<[u16; 16384]>,
    stk_y1: UnsafeCell<[u16; 16384]>,
}

unsafe impl Sync for Store {}

static STORE: Store = Store {
    a_data: UnsafeCell::new([0u8; FILE_CAP]),
    b_data: UnsafeCell::new([0u8; FILE_CAP]),
    a_lines: UnsafeCell::new([Line { off: 0, len: 0, nl: false }; MAX_LINES]),
    b_lines: UnsafeCell::new([Line { off: 0, len: 0, nl: false }; MAX_LINES]),
    blocks: UnsafeCell::new([Block { kind: 0, alen: 0, blen: 0 }; MAX_BLOCKS]),
    v1: UnsafeCell::new([0i32; V_LEN]),
    v2: UnsafeCell::new([0i32; V_LEN]),
    nblocks: UnsafeCell::new(0),
    ovf: UnsafeCell::new(false),
    chg0: UnsafeCell::new([0u8; MAX_LINES + 2]),
    chg1: UnsafeCell::new([0u8; MAX_LINES + 2]),
    eqid0: UnsafeCell::new([0u16; MAX_LINES]),
    eqid1: UnsafeCell::new([0u16; MAX_LINES]),
    seq0: UnsafeCell::new([0u16; MAX_LINES]),
    seq1: UnsafeCell::new([0u16; MAX_LINES]),
    real0: UnsafeCell::new([0u16; MAX_LINES]),
    real1: UnsafeCell::new([0u16; MAX_LINES]),
    disc0: UnsafeCell::new([0u8; MAX_LINES]),
    disc1: UnsafeCell::new([0u8; MAX_LINES]),
    ehash: UnsafeCell::new([0u16; 16384]),
    ecount0: UnsafeCell::new([0u16; MAX_LINES * 2 + 2]),
    ecount1: UnsafeCell::new([0u16; MAX_LINES * 2 + 2]),
    erep: UnsafeCell::new([0u16; MAX_LINES * 2 + 2]),
    stk_x0: UnsafeCell::new([0u16; 16384]),
    stk_x1: UnsafeCell::new([0u16; 16384]),
    stk_y0: UnsafeCell::new([0u16; 16384]),
    stk_y1: UnsafeCell::new([0u16; 16384]),
};

/* Directory snapshots: two per recursion depth (left and right). */
#[derive(Clone, Copy)]
struct DName {
    off: u32,
    len: u16,
    mode: u16,
}

#[derive(Clone, Copy)]
struct DirSnap {
    n: usize,
    used: usize,
}

struct DirStore {
    arena: UnsafeCell<[[u8; DIR_ARENA]; DIR_DEPTH * 2]>,
    names: UnsafeCell<[[DName; DIR_MAX]; DIR_DEPTH * 2]>,
    snaps: UnsafeCell<[DirSnap; DIR_DEPTH * 2]>,
}

unsafe impl Sync for DirStore {}

static DIRS: DirStore = DirStore {
    arena: UnsafeCell::new([[0u8; DIR_ARENA]; DIR_DEPTH * 2]),
    names: UnsafeCell::new([[DName { off: 0, len: 0, mode: 0 }; DIR_MAX]; DIR_DEPTH * 2]),
    snaps: UnsafeCell::new([DirSnap { n: 0, used: 0 }; DIR_DEPTH * 2]),
};

struct PatStore {
    data: UnsafeCell<[u8; 8192]>,
    len: UnsafeCell<usize>,
    spans: UnsafeCell<[(u32, u32); 64]>,
    n: UnsafeCell<usize>,
}

unsafe impl Sync for PatStore {}

static PATS: PatStore = PatStore {
    data: UnsafeCell::new([0u8; 8192]),
    len: UnsafeCell::new(0),
    spans: UnsafeCell::new([(0, 0); 64]),
    n: UnsafeCell::new(0),
};

/* ---- small output helpers --------------------------------------------- */

fn puts(out: &mut dyn Sink, s: &str) {
    out.write(s.as_bytes());
}

fn putb(out: &mut dyn Sink, b: &[u8]) {
    out.write(b);
}

fn put_u64(out: &mut dyn Sink, mut v: u64) {
    if v == 0 {
        out.write(b"0");
        return;
    }
    let mut buf = [0u8; 20];
    let mut i = buf.len();
    while v > 0 {
        i -= 1;
        buf[i] = b'0' + (v % 10) as u8;
        v /= 10;
    }
    out.write(&buf[i..]);
}

fn put_u32(out: &mut dyn Sink, v: u32) {
    put_u64(out, v as u64);
}

fn diag(out: &mut dyn Sink, name: &[u8], msg: &str) {
    puts(out, "diff: ");
    putb(out, name);
    puts(out, ": ");
    puts(out, msg);
    out.write(b"\n");
}

fn opt_err(out: &mut dyn Sink, msg: &str) {
    puts(out, "diff: ");
    puts(out, msg);
    out.write(b"\n");
    puts(out, "diff: ");
    putb(out, DIFF_TRY);
}

/* ---- options ----------------------------------------------------------- */

#[derive(Clone, Copy, PartialEq)]
enum Mode {
    Normal,
    Unified,
    Context,
    Ed,
    Rcs,
    SideBySide,
}

#[derive(Clone, Copy)]
struct CmpOpts {
    icase: bool,
    tab_exp: bool,
    trail_space: bool,
    space_change: bool,
    all_space: bool,
    blank_lines: bool,
    text: bool,
    strip_cr: bool,
    minimal: bool,
    ed_nl: bool,
}

impl CmpOpts {
    fn plain(self) -> bool {
        !self.icase
            && !self.tab_exp
            && !self.trail_space
            && !self.space_change
            && !self.all_space
    }
}

struct Opts<'a> {
    mode: Mode,
    context: usize,
    brief: bool,
    report_same: bool,
    labels: [Option<&'a [u8]>; 2],
    nlabels: usize,
    recursive: bool,
    new_file: bool,
    unidir_new: bool,
    excludes: [&'a [u8]; MAX_EXCLUDES],
    nexcludes: usize,
    starting: Option<&'a [u8]>,
    cmp: CmpOpts,
    width: usize,
    tabsize: usize,
    expand_tabs: bool,
    left_column: bool,
    suppress_common: bool,
    /* Original option tokens for the "diff ..." line GNU prints before
     * each recursively compared file pair. */
    disp: [&'a [u8]; MAX_DISP],
    ndisp: usize,
}

fn is_ws(b: u8) -> bool {
    b == b' ' || b == b'\t' || b == b'\r' || b == b'\n' || b == 0x0b || b == 0x0c
}

fn parse_num(s: &[u8]) -> Option<usize> {
    if s.is_empty() {
        return None;
    }
    let mut v = 0usize;
    for &b in s {
        if b < b'0' || b > b'9' {
            return None;
        }
        v = v.checked_mul(10)?.checked_add((b - b'0') as usize)?;
    }
    Some(v)
}

fn load_patterns<'a>(path: &[u8], shell: &Shell, opts: &mut Opts<'a>, out: &mut dyn Sink) -> bool {
    let mut abs = [0u8; PATH_MAX];
    let n = shell.abs_path(path, &mut abs);
    if n == 0 {
        diag(out, path, "No such file or directory");
        return false;
    }
    let Some(fd) = fs::open(to_str(&abs[..n]), false) else {
        diag(out, path, "No such file or directory");
        return false;
    };
    let mut buf = [0u8; 1024];
    let mut total = 0usize;
    let mut ok = true;
    loop {
        let r = fs::read(fd, &mut buf);
        if r <= 0 {
            break;
        }
        let mut i = 0usize;
        let r = r as usize;
        while i < r {
            let start = i;
            while i < r && buf[i] != b'\n' {
                i += 1;
            }
            let mut end = i;
            if end > start && buf[end - 1] == b'\r' {
                end -= 1;
            }
            if end > start {
                let plen = end - start;
                let totalp = unsafe { *PATS.len.get() };
                let np = unsafe { *PATS.n.get() };
                if totalp + plen <= 8192 && np < 64 && opts.nexcludes < MAX_EXCLUDES {
                    unsafe {
                        let dst = (PATS.data.get() as *mut u8).add(totalp);
                        let mut k = 0usize;
                        while k < plen {
                            *dst.add(k) = buf[start + k];
                            k += 1;
                        }
                        *((PATS.spans.get() as *mut (u32, u32)).add(np)) =
                            (totalp as u32, plen as u32);
                        *PATS.len.get() = totalp + plen;
                        *PATS.n.get() = np + 1;
                    }
                    let slice = unsafe {
                        core::slice::from_raw_parts(
                            (PATS.data.get() as *const u8).add(totalp),
                            plen,
                        )
                    };
                    opts.excludes[opts.nexcludes] = slice;
                    opts.nexcludes += 1;
                } else {
                    ok = false;
                }
            }
            if i < r && buf[i] == b'\n' {
                i += 1;
            }
        }
        total += r;
        if total > 65536 {
            break;
        }
    }
    fs::close(fd);
    if !ok {
        puts(out, "diff: too many exclude patterns for nsh diff\n");
    }
    ok
}

fn add_disp<'a>(opts: &mut Opts<'a>, tok: &'a [u8]) {
    if opts.ndisp < MAX_DISP {
        opts.disp[opts.ndisp] = tok;
        opts.ndisp += 1;
    }
}

fn parse_opt_num(s: &[u8], what: &[u8], out: &mut dyn Sink) -> Option<usize> {
    match parse_num(s) {
        Some(v) => Some(v),
        None => {
            puts(out, "diff: invalid ");
            putb(out, what);
            puts(out, " value '");
            putb(out, s);
            puts(out, "'\n");
            puts(out, "diff: ");
            putb(out, DIFF_TRY);
            None
        }
    }
}

/* ---- line loading & canonical comparison ------------------------------ */

#[derive(Clone, Copy)]
struct Canon<'a, 'b> {
    s: &'a [u8],
    i: usize,
    col: usize,
    tab_left: usize,
    o: CmpOpts,
    _mark: core::marker::PhantomData<&'b ()>,
}

impl<'a, 'b> Canon<'a, 'b> {
    fn new(s: &'a [u8], o: CmpOpts) -> Canon<'a, 'b> {
        Canon {
            s,
            i: 0,
            col: 0,
            tab_left: 0,
            o,
            _mark: core::marker::PhantomData,
        }
    }

    fn read_exp(&mut self) -> Option<u8> {
        if self.tab_left > 0 {
            self.tab_left -= 1;
            self.col += 1;
            return Some(b' ');
        }
        if self.i >= self.s.len() {
            return None;
        }
        let b = self.s[self.i];
        self.i += 1;
        if b == b'\r' && self.i == self.s.len() && self.o.strip_cr {
            return None;
        }
        if self.o.tab_exp && b == b'\t' {
            let stop = (self.col / 8 + 1) * 8;
            let n = stop - self.col;
            self.col += 1;
            self.tab_left = n - 1;
            return Some(b' ');
        }
        self.col += 1;
        Some(b)
    }

    fn next(&mut self) -> Option<u8> {
        loop {
            let c = self.read_exp()?;
            if self.o.all_space {
                if is_ws(c) {
                    continue;
                }
            }
            if self.o.space_change && is_ws(c) {
                let mut look = *self;
                while let Some(x) = look.read_exp() {
                    if !is_ws(x) {
                        break;
                    }
                }
                let mut probe = look;
                if probe.read_exp().is_none() {
                    return None;
                }
                return Some(b' ');
            }
            if self.o.trail_space && is_ws(c) {
                let mut probe = *self;
                let mut rest_ws = true;
                while let Some(x) = probe.read_exp() {
                    if !is_ws(x) {
                        rest_ws = false;
                        break;
                    }
                }
                if rest_ws {
                    return None;
                }
            }
            let low = if self.o.icase {
                if c >= b'A' && c <= b'Z' { c + 32 } else { c }
            } else {
                c
            };
            return Some(low);
        }
    }
}

fn line_ptr(side: usize) -> *mut Line {
    match side {
        0 => STORE.a_lines.get() as *mut Line,
        _ => STORE.b_lines.get() as *mut Line,
    }
}

fn data_ptr(side: usize) -> *mut u8 {
    match side {
        0 => STORE.a_data.get() as *mut u8,
        _ => STORE.b_data.get() as *mut u8,
    }
}

fn line_at(side: usize, idx: usize) -> Line {
    unsafe { *line_ptr(side).add(idx) }
}

fn line_bytes(side: usize, idx: usize, strip_cr: bool) -> &'static [u8] {
    let r = line_at(side, idx);
    let mut len = r.len as usize;
    let p = unsafe { data_ptr(side).add(r.off as usize) };
    if strip_cr && len > 0 && unsafe { *p.add(len - 1) } == b'\r' {
        len -= 1;
    }
    unsafe { core::slice::from_raw_parts(p, len) }
}

fn line_nl(side: usize, idx: usize) -> bool {
    line_at(side, idx).nl
}

fn line_is_blank(side: usize, idx: usize) -> bool {
    let b = line_bytes(side, idx, false);
    let mut i = 0usize;
    while i < b.len() {
        if !is_ws(b[i]) {
            return false;
        }
        i += 1;
    }
    true
}

fn lines_eq_any(s0: usize, i0: usize, s1: usize, i1: usize, o: CmpOpts) -> bool {
    if !o.ed_nl && line_nl(s0, i0) != line_nl(s1, i1) {
        return false;
    }
    let sa = line_bytes(s0, i0, o.strip_cr);
    let sb = line_bytes(s1, i1, o.strip_cr);
    if sa == sb {
        return true;
    }
    if o.plain() && !o.strip_cr {
        return false;
    }
    let mut ia = Canon::new(sa, o);
    let mut ib = Canon::new(sb, o);
    loop {
        match (ia.next(), ib.next()) {
            (None, None) => return true,
            (Some(x), Some(y)) if x == y => {}
            _ => return false,
        }
    }
}

fn lines_eq(a: usize, b: usize, o: CmpOpts) -> bool {
    lines_eq_any(0, a, 1, b, o)
}

fn parse_lines(side: usize, len: usize) -> BufInfo {
    let ptr = data_ptr(side);
    let lptr = line_ptr(side);
    let mut n = 0usize;
    let mut binary = false;
    let mut i = 0usize;
    while i < len {
        if unsafe { *ptr.add(i) } == 0 {
            binary = true;
        }
        i += 1;
    }
    if len == 0 {
        return BufInfo { len, nlines: 0, binary };
    }
    i = 0;
    while i < len {
        let start = i;
        while i < len && unsafe { *ptr.add(i) } != b'\n' {
            i += 1;
        }
        let has_nl = i < len && unsafe { *ptr.add(i) } == b'\n';
        let llen = i - start;
        if n >= MAX_LINES {
            unsafe { *STORE.ovf.get() = true; }
            break;
        }
        unsafe {
            *lptr.add(n) = Line { off: start as u32, len: llen as u32, nl: has_nl };
        }
        n += 1;
        if has_nl {
            i += 1;
        }
    }
    BufInfo { len, nlines: n, binary }
}

fn load_side(
    side: usize,
    shell: &Shell,
    name: &[u8],
    stdin: &mut Stdin,
    missing: bool,
    out: &mut dyn Sink,
) -> Option<BufInfo> {
    unsafe { *STORE.ovf.get() = false; }
    if missing || name == b"-" {
        let data = unsafe { core::slice::from_raw_parts_mut(data_ptr(side), FILE_CAP) };
        let mut used = 0usize;
        if !missing {
            loop {
                if used == FILE_CAP {
                    let mut extra = [0u8; 1];
                    if stdin.read(&mut extra) > 0 {
                        puts(out, "diff: file too large for nsh diff: ");
                        putb(out, name);
                        out.write(b"\n");
                        return None;
                    }
                    break;
                }
                let r = stdin.read(&mut data[used..]);
                if r == 0 {
                    break;
                }
                used += r;
            }
        }
        let info = parse_lines(side, used);
        if unsafe { *STORE.ovf.get() } {
            puts(out, "diff: too many lines for nsh diff: ");
            putb(out, name);
            out.write(b"\n");
            return None;
        }
        return Some(info);
    }
    let mut abs = [0u8; PATH_MAX];
    let n = shell.abs_path(name, &mut abs);
    if n == 0 {
        diag(out, name, "No such file or directory");
        return None;
    }
    let ap = to_str(&abs[..n]);
    match fs::stat(ap) {
        None => {
            diag(out, name, "No such file or directory");
            return None;
        }
        Some(st) if st.mode == fs::MODE_DIR => {
            diag(out, name, "Is a directory");
            return None;
        }
        Some(_) => {}
    }
    let Some(fd) = fs::open(ap, false) else {
        diag(out, name, "Permission denied");
        return None;
    };
    let data = unsafe { core::slice::from_raw_parts_mut(data_ptr(side), FILE_CAP) };
    let mut used = 0usize;
    let mut read_err = false;
    loop {
        if used == FILE_CAP {
            let mut extra = [0u8; 1];
            let r = fs::read(fd, &mut extra);
            if r > 0 {
                fs::close(fd);
                puts(out, "diff: file too large for nsh diff (limit 131072 bytes): ");
                putb(out, name);
                out.write(b"\n");
                return None;
            }
            if r < 0 {
                read_err = true;
            }
            break;
        }
        let r = fs::read(fd, &mut data[used..]);
        if r < 0 {
            read_err = true;
            break;
        }
        if r == 0 {
            break;
        }
        used += r as usize;
    }
    fs::close(fd);
    if read_err {
        diag(out, name, "Input/output error");
        return None;
    }
    let info = parse_lines(side, used);
    if unsafe { *STORE.ovf.get() } {
        puts(out, "diff: too many lines for nsh diff (limit 4096): ");
        putb(out, name);
        out.write(b"\n");
        return None;
    }
    Some(info)
}

/* ---- GNU diffutils 3.8 comparison core ------------------------------- */
/* Ported behavior of discard_confusing_lines(), compareseq()/diag() from
 * lib/diffseq.h and shift_boundaries() from src/analyze.c.  Lines are
 * mapped to cross-file equivalence-class ids; lines with no counterpart
 * (or provisionally confusing repeated lines) are discarded before Myers'
 * bidirectional midpoint search, exactly as GNU does, so alignment choices
 * match GNU diff on repeated-line inputs. */

fn line_hash(side: usize, idx: usize, o: CmpOpts) -> u32 {
    let mut h: u32 = 2166136261;
    let b = line_bytes(side, idx, o.strip_cr);
    if o.plain() {
        let mut i = 0usize;
        while i < b.len() {
            h ^= b[i] as u32;
            h = h.wrapping_mul(16777619);
            i += 1;
        }
    } else {
        let mut c = Canon::new(b, o);
        while let Some(x) = c.next() {
            h ^= x as u32;
            h = h.wrapping_mul(16777619);
        }
    }
    h ^= if o.ed_nl {
        0x33u32
    } else if line_nl(side, idx) {
        0x9eu32
    } else {
        0x11u32
    };
    h.wrapping_mul(16777619)
}

fn common_ends(n0: usize, n1: usize, o: CmpOpts, horizon: usize) -> (usize, usize) {
    /* GNU find_identical_ends(): identical char prefix/suffix are removed
     * before hashing, but unified/context output keeps up to HORIZON
     * (= context count) matching lines at each end so shift_boundaries can
     * move boundary hunks across them. */
    let mut p = 0usize;
    while p < n0 && p < n1 {
        if (!o.ed_nl && line_nl(0, p) != line_nl(1, p))
            || line_bytes(0, p, o.strip_cr) != line_bytes(1, p, o.strip_cr)
        {
            break;
        }
        p += 1;
    }
    let pre = if p > horizon { p - horizon } else { 0 };
    let mut s = 0usize;
    while s < n0 - pre && s < n1 - pre {
        let ia = n0 - 1 - s;
        let ib = n1 - 1 - s;
        if (!o.ed_nl && line_nl(0, ia) != line_nl(1, ib))
            || line_bytes(0, ia, o.strip_cr) != line_bytes(1, ib, o.strip_cr)
        {
            break;
        }
        s += 1;
    }
    let suf = if s > horizon { s - horizon } else { 0 };
    (pre, suf)
}

fn build_equiv_classes(n0: usize, n1: usize, pre0: usize, suf0: usize, pre1: usize, suf1: usize, o: CmpOpts) -> usize {
    unsafe {
        let ht = &mut *STORE.ehash.get();
        let mut i = 0usize;
        while i < ht.len() {
            ht[i] = 0;
            i += 1;
        }
        let c0 = &mut *STORE.ecount0.get();
        let c1 = &mut *STORE.ecount1.get();
        let mut k = 0usize;
        while k < c0.len() {
            c0[k] = 0;
            c1[k] = 0;
            k += 1;
        }
    }
    let mut nclass: u16 = 1;
    let mut side = 0usize;
    while side < 2 {
        let (lo, hi) = if side == 0 {
            (pre0, n0 - suf0)
        } else {
            (pre1, n1 - suf1)
        };
        let mut idx = lo;
        while idx < hi {
            let h = line_hash(side, idx, o);
            let mut slot = (h as usize) & 16383;
            let mut probes = 0usize;
            let assigned = loop {
                let cid = unsafe { (*STORE.ehash.get())[slot] };
                if cid == 0 {
                    let new_id = nclass;
                    nclass = nclass.wrapping_add(1);
                    unsafe {
                        (*STORE.ehash.get())[slot] = new_id;
                        (*STORE.erep.get())[new_id as usize] =
                            ((side as u16) << 15) | (idx as u16);
                    }
                    break new_id;
                }
                let rep = unsafe { (*STORE.erep.get())[cid as usize] };
                let rs = ((rep >> 15) & 1) as usize;
                let ri = (rep & 0x7fff) as usize;
                if lines_eq_any(side, idx, rs, ri, o) {
                    break cid;
                }
                probes += 1;
                if probes >= 16384 {
                    /* Table cannot be full with <= 8192 lines, but keep a
                     * safe fallback instead of looping indefinitely. */
                    break cid;
                }
                slot = (slot + 1) & 16383;
            };
            unsafe {
                let arr = if side == 0 { &mut *STORE.eqid0.get() } else { &mut *STORE.eqid1.get() };
                arr[idx] = assigned;
                if side == 0 {
                    (*STORE.ecount0.get())[assigned as usize] =
                        (*STORE.ecount0.get())[assigned as usize].wrapping_add(1);
                } else {
                    (*STORE.ecount1.get())[assigned as usize] =
                        (*STORE.ecount1.get())[assigned as usize].wrapping_add(1);
                }
            }
            idx += 1;
        }
        side += 1;
    }
    nclass as usize
}

fn discard_confusing_lines(ma: usize, mb: usize, pre: usize, o: CmpOpts) {
    /* Generate marks 1 (definite discard: no match in other file) and
     * 2 (provisional discard: very frequent line), then resolve runs per
     * GNU diffutils analyze.c. */
    let mut f = 0usize;
    while f < 2 {
        let end = if f == 0 { ma } else { mb };
        let mut many: usize = 5;
        let mut tem: usize = end / 64;
        loop {
            tem >>= 2;
            if tem == 0 {
                break;
            }
            many *= 2;
        }
        let mut i = 0usize;
        while i < end {
            let cid = unsafe {
                if f == 0 { (*STORE.eqid0.get())[pre + i] } else { (*STORE.eqid1.get())[pre + i] }
            };
            let mut d = 0u8;
            if cid != 0 {
                let nmatch = unsafe {
                    if f == 0 {
                        (*STORE.ecount1.get())[cid as usize]
                    } else {
                        (*STORE.ecount0.get())[cid as usize]
                    }
                } as usize;
                if nmatch == 0 {
                    d = 1;
                } else if nmatch > many {
                    d = 2;
                }
            }
            unsafe {
                if f == 0 { (*STORE.disc0.get())[pre + i] = d; } else { (*STORE.disc1.get())[pre + i] = d; }
            }
            i += 1;
        }
        let disc: &mut [u8] = unsafe {
            if f == 0 {
                core::slice::from_raw_parts_mut((*STORE.disc0.get()).as_mut_ptr().add(pre), end)
            } else {
                core::slice::from_raw_parts_mut((*STORE.disc1.get()).as_mut_ptr().add(pre), end)
            }
        };
        let mut i = 0usize;
        while i < end {
            if disc[i] == 2 {
                disc[i] = 0;
            } else if disc[i] != 0 {
                let mut j = i;
                let mut provisional = 0usize;
                while j < end {
                    if disc[j] == 0 {
                        break;
                    }
                    if disc[j] == 2 {
                        provisional += 1;
                    }
                    j += 1;
                }
                while j > i && disc[j - 1] == 2 {
                    j -= 1;
                    disc[j] = 0;
                    provisional -= 1;
                }
                let length = j - i;
                if provisional * 4 > length {
                    let mut k = j;
                    while k > i {
                        k -= 1;
                        if disc[k] == 2 {
                            disc[k] = 0;
                        }
                    }
                } else {
                    let mut minimum = 1usize;
                    let mut tem = length >> 2;
                    loop {
                        tem >>= 2;
                        if tem == 0 {
                            break;
                        }
                        minimum <<= 1;
                    }
                    minimum += 1;
                    let mut jj: isize = 0;
                    let mut consec: isize = 0;
                    while jj < length as isize {
                        if disc[i + jj as usize] != 2 {
                            consec = 0;
                        } else {
                            consec += 1;
                            if minimum as isize == consec {
                                jj -= consec;
                            } else if (minimum as isize) < consec {
                                disc[i + jj as usize] = 0;
                            }
                        }
                        jj += 1;
                    }
                    let mut consec = 0usize;
                    let mut jj = 0usize;
                    while jj < length {
                        if jj >= 8 && disc[i + jj] == 1 {
                            break;
                        }
                        if disc[i + jj] == 2 {
                            consec = 0;
                            disc[i + jj] = 0;
                        } else if disc[i + jj] == 0 {
                            consec = 0;
                        } else {
                            consec += 1;
                        }
                        if consec == 3 {
                            break;
                        }
                        jj += 1;
                    }
                    i += length - 1;
                    let mut consec = 0usize;
                    let mut jj = 0usize;
                    while jj < length {
                        if jj >= 8 && disc[i - jj] == 1 {
                            break;
                        }
                        if disc[i - jj] == 2 {
                            consec = 0;
                            disc[i - jj] = 0;
                        } else if disc[i - jj] == 0 {
                            consec = 0;
                        } else {
                            consec += 1;
                        }
                        if consec == 3 {
                            break;
                        }
                        jj += 1;
                    }
                }
            }
            i += 1;
        }
        f += 1;
    }
    let _ = o;
}

fn veq(x: i32, y: i32) -> bool {
    if x < 0 || y < 0 {
        return false;
    }
    let a = unsafe { (*STORE.seq0.get())[x as usize] };
    let b = unsafe { (*STORE.seq1.get())[y as usize] };
    a == b
}

fn diag_mid(xoff: i32, xlim: i32, yoff: i32, ylim: i32, off: i32) -> (i32, i32) {
    let dmin = xoff - ylim;
    let dmax = xlim - yoff;
    let fmid = xoff - yoff;
    let bmid = xlim - ylim;
    let mut fmin = fmid;
    let mut fmax = fmid;
    let mut bmin = bmid;
    let mut bmax = bmid;
    let odd = ((fmid - bmid) & 1) != 0;
    let fd = unsafe { &mut *STORE.v1.get() };
    let bd = unsafe { &mut *STORE.v2.get() };
    let fi = |d: i32| -> usize { (d + off) as usize };
    fd[fi(fmid)] = xoff;
    bd[fi(bmid)] = xlim;
    let mut c = 1i32;
    loop {
        if fmin > dmin {
            fmin -= 1;
            fd[fi(fmin - 1)] = -1;
        } else {
            fmin += 1;
        }
        if fmax < dmax {
            fmax += 1;
            fd[fi(fmax + 1)] = -1;
        } else {
            fmax -= 1;
        }
        let mut d = fmax;
        while d >= fmin {
            let tlo = fd[fi(d - 1)];
            let thi = fd[fi(d + 1)];
            let x0 = if tlo < thi { thi } else { tlo + 1 };
            let mut x = x0;
            let mut y = x0 - d;
            while x < xlim && y < ylim && veq(x, y) {
                x += 1;
                y += 1;
            }
            fd[fi(d)] = x;
            if odd && bmin <= d && d <= bmax && bd[fi(d)] <= x {
                return (x, y);
            }
            d -= 2;
        }
        if bmin > dmin {
            bmin -= 1;
            bd[fi(bmin - 1)] = i32::MAX;
        } else {
            bmin += 1;
        }
        if bmax < dmax {
            bmax += 1;
            bd[fi(bmax + 1)] = i32::MAX;
        } else {
            bmax -= 1;
        }
        d = bmax;
        while d >= bmin {
            let tlo = bd[fi(d - 1)];
            let thi = bd[fi(d + 1)];
            let x0 = if tlo < thi { tlo } else { thi - 1 };
            let mut x = x0;
            let mut y = x0 - d;
            while x > xoff && y > yoff && veq(x - 1, y - 1) {
                x -= 1;
                y -= 1;
            }
            bd[fi(d)] = x;
            if !odd && fmin <= d && d <= fmax && x <= fd[fi(d)] {
                return (x, y);
            }
            d -= 2;
        }
        c += 1;
        if c > xoff + xlim + yoff + ylim + 16 {
            /* Defensive bound; should never be reached. */
            return (xlim, ylim);
        }
    }
}

fn compareseq(ulen0: usize, ulen1: usize) {
    let sx0 = unsafe { &mut *STORE.stk_x0.get() };
    let sx1 = unsafe { &mut *STORE.stk_x1.get() };
    let sy0 = unsafe { &mut *STORE.stk_y0.get() };
    let sy1 = unsafe { &mut *STORE.stk_y1.get() };
    let mut sp = 1usize;
    sx0[0] = 0;
    sx1[0] = ulen0 as u16;
    sy0[0] = 0;
    sy1[0] = ulen1 as u16;
    let off = ulen1 as i32 + 1;
    while sp > 0 {
        sp -= 1;
        let mut xoff = sx0[sp] as i32;
        let mut xlim = sx1[sp] as i32;
        let mut yoff = sy0[sp] as i32;
        let mut ylim = sy1[sp] as i32;
        while xoff < xlim && yoff < ylim && veq(xoff, yoff) {
            xoff += 1;
            yoff += 1;
        }
        while xoff < xlim && yoff < ylim && veq(xlim - 1, ylim - 1) {
            xlim -= 1;
            ylim -= 1;
        }
        if xoff == xlim {
            let mut y = yoff;
            while y < ylim {
                let ri = unsafe { (*STORE.real1.get())[y as usize] } as i32;
                chg_set(1, ri, 1);
                y += 1;
            }
            continue;
        }
        if yoff == ylim {
            let mut x = xoff;
            while x < xlim {
                let ri = unsafe { (*STORE.real0.get())[x as usize] } as i32;
                chg_set(0, ri, 1);
                x += 1;
            }
            continue;
        }
        let (xm, ym) = diag_mid(xoff, xlim, yoff, ylim, off);
        if ((xm == xoff && ym == yoff) || (xm == xlim && ym == ylim))
            || (xm < xoff || xm > xlim || ym < yoff || ym > ylim)
        {
            /* Defensive fallback: record the whole core as changed. */
            let mut x = xoff;
            while x < xlim {
                let ri = unsafe { (*STORE.real0.get())[x as usize] } as i32;
                chg_set(0, ri, 1);
                x += 1;
            }
            let mut y = yoff;
            while y < ylim {
                let ri = unsafe { (*STORE.real1.get())[y as usize] } as i32;
                chg_set(1, ri, 1);
                y += 1;
            }
            continue;
        }
        if sp + 2 > 16384 {
            unsafe { *STORE.ovf.get() = true; }
            return;
        }
        sx0[sp] = xoff as u16;
        sx1[sp] = xm as u16;
        sy0[sp] = yoff as u16;
        sy1[sp] = ym as u16;
        sp += 1;
        sx0[sp] = xm as u16;
        sx1[sp] = xlim as u16;
        sy0[sp] = ym as u16;
        sy1[sp] = ylim as u16;
        sp += 1;
    }
}

fn chg_get(side: usize, idx: i32, len: usize) -> u8 {
    if idx < 0 || idx as usize >= len {
        return 0;
    }
    unsafe {
        let arr = if side == 0 { &*STORE.chg0.get() } else { &*STORE.chg1.get() };
        arr[idx as usize]
    }
}

fn chg_set(side: usize, idx: i32, v: u8) {
    if idx < 0 {
        return;
    }
    unsafe {
        let arr = if side == 0 { &mut *STORE.chg0.get() } else { &mut *STORE.chg1.get() };
        if (idx as usize) < arr.len() {
            arr[idx as usize] = v;
        }
    }
}

fn equiv_get(side: usize, idx: usize) -> u16 {
    unsafe {
        if side == 0 {
            (*STORE.eqid0.get())[idx]
        } else {
            (*STORE.eqid1.get())[idx]
        }
    }
}

fn shift_boundaries(pre: usize, ma: usize, mb: usize, nlines_a: usize, nlines_b: usize) {
    let mut f = 0usize;
    while f < 2 {
        let f_mid = if f == 0 { ma } else { mb };
        let f_len = if f == 0 { nlines_a } else { nlines_b };
        let o_side = 1 - f;
        let o_len = if o_side == 0 { nlines_a } else { nlines_b };
        let base = pre as i32;
        let i_end = (pre + f_mid) as i32;
        let mut i = base;
        let mut j = base;
        loop {
            while i < i_end && chg_get(f, i, f_len) == 0 {
                loop {
                    let v = chg_get(o_side, j, o_len);
                    j += 1;
                    if v == 0 {
                        break;
                    }
                }
                i += 1;
            }
            if i == i_end {
                break;
            }
            let mut start = i;
            loop {
                i += 1;
                if i >= i_end || chg_get(f, i, f_len) == 0 {
                    break;
                }
            }
            while chg_get(o_side, j, o_len) != 0 {
                j += 1;
            }
            let mut corresponding;
            loop {
                let runlength = i - start;
                while start > 0
                    && equiv_get(f, (start - 1) as usize) == equiv_get(f, (i - 1) as usize)
                {
                    start -= 1;
                    chg_set(f, start, 1);
                    i -= 1;
                    chg_set(f, i, 0);
                    while start > 0 && chg_get(f, start - 1, f_len) != 0 {
                        start -= 1;
                    }
                    loop {
                        j -= 1;
                        if chg_get(o_side, j, o_len) == 0 {
                            break;
                        }
                    }
                }
                corresponding = if chg_get(o_side, j - 1, o_len) != 0 { i } else { i_end };
                while i != i_end
                    && equiv_get(f, start as usize) == equiv_get(f, i as usize)
                {
                    chg_set(f, start, 0);
                    start += 1;
                    chg_set(f, i, 1);
                    i += 1;
                    while chg_get(f, i, f_len) != 0 {
                        i += 1;
                    }
                    loop {
                        j += 1;
                        if chg_get(o_side, j, o_len) == 0 {
                            break;
                        }
                        corresponding = i;
                    }
                }
                if runlength == i - start {
                    break;
                }
            }
            while corresponding < i {
                start -= 1;
                chg_set(f, start, 1);
                i -= 1;
                chg_set(f, i, 0);
                loop {
                    j -= 1;
                    if chg_get(o_side, j, o_len) == 0 {
                        break;
                    }
                }
            }
        }
        f += 1;
    }
}

fn rebuild_blocks_from_changed(
    nlines_a: usize,
    nlines_b: usize,
    pre: usize,
    ma: usize,
    mb: usize,
    suf: usize,
) {
    let blocks = unsafe { &mut *STORE.blocks.get() };
    let mut w = 0usize;
    let mut push = |kind: u8, alen: usize, blen: usize| {
        if alen == 0 && blen == 0 {
            return;
        }
        if w > 0 && blocks[w - 1].kind == kind {
            blocks[w - 1].alen += alen as u32;
            blocks[w - 1].blen += blen as u32;
        } else if w < MAX_BLOCKS {
            blocks[w] = Block { kind, alen: alen as u32, blen: blen as u32 };
            w += 1;
        }
    };
    if pre > 0 {
        push(0, pre, pre);
    }
    let mut i0 = 0usize;
    let mut i1 = 0usize;
    while i0 < ma || i1 < mb {
        let c0 = i0 < ma && chg_get(0, (pre + i0) as i32, nlines_a) != 0;
        let c1 = i1 < mb && chg_get(1, (pre + i1) as i32, nlines_b) != 0;
        if c0 || c1 {
            let s0 = i0;
            let s1 = i1;
            while i0 < ma && chg_get(0, (pre + i0) as i32, nlines_a) != 0 {
                i0 += 1;
            }
            while i1 < mb && chg_get(1, (pre + i1) as i32, nlines_b) != 0 {
                i1 += 1;
            }
            push(1, i0 - s0, i1 - s1);
        } else if i0 < ma && i1 < mb {
            let s = i0;
            while i0 < ma
                && i1 < mb
                && chg_get(0, (pre + i0) as i32, nlines_a) == 0
                && chg_get(1, (pre + i1) as i32, nlines_b) == 0
            {
                i0 += 1;
                i1 += 1;
            }
            let n = i0 - s;
            push(0, n, n);
        } else {
            /* Only one side has middle lines left (defensive). */
            if i0 < ma {
                let s = i0;
                while i0 < ma {
                    i0 += 1;
                }
                push(1, i0 - s, 0);
            } else {
                let s = i1;
                while i1 < mb {
                    i1 += 1;
                }
                push(1, 0, i1 - s);
            }
        }
    }
    if suf > 0 {
        push(0, suf, suf);
    }
    unsafe { *STORE.nblocks.get() = w; }
}

fn compute_diff(nlines_a: usize, nlines_b: usize, o: CmpOpts, horizon: usize) {
    unsafe {
        *STORE.nblocks.get() = 0;
        *STORE.ovf.get() = false;
        let c0 = &mut *STORE.chg0.get();
        let c1 = &mut *STORE.chg1.get();
        let d0 = &mut *STORE.disc0.get();
        let d1 = &mut *STORE.disc1.get();
        let mut i = 0usize;
        while i < MAX_LINES + 2 {
            c0[i] = 0;
            c1[i] = 0;
            i += 1;
        }
        i = 0;
        while i < MAX_LINES {
            d0[i] = 0;
            d1[i] = 0;
            i += 1;
        }
    }
    let (pre, suf) = common_ends(nlines_a, nlines_b, o, horizon);
    let ma = nlines_a - pre - suf;
    let mb = nlines_b - pre - suf;
    if ma > 0 || mb > 0 {
        let _nclass = build_equiv_classes(nlines_a, nlines_b, pre, suf, pre, suf, o);
        let discard = !o.minimal;
        if discard {
            discard_confusing_lines(ma, mb, pre, o);
        }
        let mut u0 = 0usize;
        let mut u1 = 0usize;
        let mut i = 0usize;
        while i < ma {
            let full = pre + i;
            let cid = equiv_get(0, full);
            let d = unsafe { (*STORE.disc0.get())[full] };
            if discard && d != 0 {
                chg_set(0, full as i32, 1);
            } else {
                unsafe {
                    (*STORE.seq0.get())[u0] = cid;
                    (*STORE.real0.get())[u0] = full as u16;
                }
                u0 += 1;
            }
            i += 1;
        }
        i = 0;
        while i < mb {
            let full = pre + i;
            let cid = equiv_get(1, full);
            let d = unsafe { (*STORE.disc1.get())[full] };
            if discard && d != 0 {
                chg_set(1, full as i32, 1);
            } else {
                unsafe {
                    (*STORE.seq1.get())[u1] = cid;
                    (*STORE.real1.get())[u1] = full as u16;
                }
                u1 += 1;
            }
            i += 1;
        }
        compareseq(u0, u1);
        shift_boundaries(pre, ma, mb, nlines_a, nlines_b);
    }
    rebuild_blocks_from_changed(nlines_a, nlines_b, pre, ma, mb, suf);
}

fn block_is_blank_change(block: Block) -> bool {
    /* Called while scanning with running positions; handled by caller with
     * ranges, so this helper checks line arrays via indices passed in. */
    let _ = block;
    false
}

fn block_significant(
    kind: u8,
    a0: usize,
    alen: usize,
    b0: usize,
    blen: usize,
    o: CmpOpts,
) -> bool {
    if kind == 0 {
        return false;
    }
    if !o.blank_lines {
        return true;
    }
    let mut i = 0usize;
    while i < alen {
        if a0 + i < MAX_LINES && !line_is_blank(0, a0 + i) {
            return true;
        }
        i += 1;
    }
    i = 0;
    while i < blen {
        if b0 + i < MAX_LINES && !line_is_blank(1, b0 + i) {
            return true;
        }
        i += 1;
    }
    false
}

/* ---- header timestamps ------------------------------------------------ */

fn write_two(out: &mut dyn Sink, v: u32) {
    out.write(&[b'0' + ((v / 10) % 10) as u8, b'0' + (v % 10) as u8]);
}

fn write_iso_stamp(out: &mut dyn Sink) {
    const MON: [usize; 1] = [0];
    let _ = MON;
    let now = crate::sys::localtime();
    let (y, mo, d, h, mi, s) = match now {
        Some(t) => (t.year as u32, t.month as u32, t.day as u32,
                    t.hour as u32, t.minute as u32, t.second as u32),
        None => (1970, 1, 1, 0, 0, 0),
    };
    let mut b = [0u8; 4];
    b[0] = b'0' + ((y / 1000) % 10) as u8;
    b[1] = b'0' + ((y / 100) % 10) as u8;
    b[2] = b'0' + ((y / 10) % 10) as u8;
    b[3] = b'0' + (y % 10) as u8;
    out.write(&b);
    out.write(b"-");
    write_two(out, mo);
    out.write(b"-");
    write_two(out, d);
    out.write(b" ");
    write_two(out, h);
    out.write(b":");
    write_two(out, mi);
    out.write(b":");
    write_two(out, s);
    out.write(b".000000000 ");
    let tz = crate::sys::tz_hours().unwrap_or(0);
    out.write(if tz < 0 { b"-" } else { b"+" });
    let at = if tz < 0 { -tz } else { tz } as u32;
    write_two(out, at);
    out.write(b"00");
}

fn write_ctx_stamp(out: &mut dyn Sink) {
    const DAY: [&str; 7] = ["Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"];
    const MON: [&str; 12] = ["Jan", "Feb", "Mar", "Apr", "May", "Jun",
                             "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"];
    let now = crate::sys::localtime();
    let (y, mo, d, h, mi, s, wd) = match now {
        Some(t) => (t.year as u32, t.month as u32, t.day as u32,
                    t.hour as u32, t.minute as u32, t.second as u32, t.weekday as usize),
        None => (1970, 1, 1, 0, 0, 0, 4),
    };
    puts(out, DAY[wd % 7]);
    out.write(b" ");
    puts(out, MON[if mo >= 1 && mo <= 12 { (mo - 1) as usize } else { 0 }]);
    out.write(b" ");
    if d < 10 {
        out.write(b" ");
        out.write(&[b'0' + d as u8]);
    } else {
        write_two(out, d);
    }
    out.write(b" ");
    write_two(out, h);
    out.write(b":");
    write_two(out, mi);
    out.write(b":");
    write_two(out, s);
    out.write(b" ");
    let mut b = [0u8; 4];
    b[0] = b'0' + ((y / 1000) % 10) as u8;
    b[1] = b'0' + ((y / 100) % 10) as u8;
    b[2] = b'0' + ((y / 10) % 10) as u8;
    b[3] = b'0' + (y % 10) as u8;
    out.write(&b);
}

fn header_line(
    out: &mut dyn Sink,
    mark: &[u8],
    name: &[u8],
    label: Option<&[u8]>,
    unified: bool,
) {
    putb(out, mark);
    out.write(b" ");
    if let Some(l) = label {
        putb(out, l);
    } else {
        putb(out, name);
        out.write(b"\t");
        if unified {
            write_iso_stamp(out);
        } else {
            write_ctx_stamp(out);
        }
    }
    out.write(b"\n");
}

/* ---- line output ------------------------------------------------------- */

fn line_out(
    out: &mut dyn Sink,
    prefix: &[u8],
    side: usize,
    idx: usize,
    o: CmpOpts,
) {
    putb(out, prefix);
    putb(out, line_bytes(side, idx, o.strip_cr));
    out.write(b"\n");
    if !line_nl(side, idx) {
        puts(out, "\\ No newline at end of file\n");
    }
}

fn write_range_normal(out: &mut dyn Sink, start: usize, len: usize) {
    put_u64(out, start as u64);
    if len > 1 {
        out.write(b",");
        put_u64(out, (start + len - 1) as u64);
    }
}

fn write_unified_range(out: &mut dyn Sink, start: usize, count: usize) {
    if count == 0 {
        put_u64(out, start as u64);
        out.write(b",0");
    } else if count == 1 {
        put_u64(out, (start + 1) as u64);
    } else {
        put_u64(out, (start + 1) as u64);
        out.write(b",");
        put_u64(out, count as u64);
    }
}

fn write_ctx_range(out: &mut dyn Sink, start: usize, count: usize) {
    if count == 0 {
        put_u64(out, start as u64);
    } else if count == 1 {
        put_u64(out, (start + 1) as u64);
    } else {
        put_u64(out, (start + 1) as u64);
        out.write(b",");
        put_u64(out, (start + count) as u64);
    }
}

fn write_disp_quoted(out: &mut dyn Sink, s: &[u8]) {
    let mut safe = s.len() > 0;
    let mut i = 0usize;
    while i < s.len() {
        let c = s[i];
        if !(c.is_ascii_alphanumeric() || c == b'_' || c == b'.' || c == b'/' || c == b'+' || c == b'-') {
            safe = false;
            break;
        }
        i += 1;
    }
    if safe {
        putb(out, s);
    } else {
        out.write(b"'");
        i = 0;
        while i < s.len() {
            if s[i] == b'\'' {
                puts(out, "'\\''");
            } else {
                out.write(&[s[i]]);
            }
            i += 1;
        }
        out.write(b"'");
    }
}

fn write_dir_header(opts: &Opts, p1: &[u8], p2: &[u8], out: &mut dyn Sink) {
    puts(out, "diff");
    let mut k = 0usize;
    while k < opts.ndisp {
        out.write(b" ");
        write_disp_quoted(out, opts.disp[k]);
        k += 1;
    }
    out.write(b" ");
    write_disp_quoted(out, p1);
    out.write(b" ");
    write_disp_quoted(out, p2);
    out.write(b"\n");
}

/* ---- file pair comparison --------------------------------------------- */

#[derive(Clone, Copy)]
struct Hunk {
    os: usize,
    oe: usize,
    ns: usize,
    ne: usize,
}

fn significant_change(
    block: Block,
    a0: usize,
    b0: usize,
    o: CmpOpts,
) -> bool {
    block_significant(
        block.kind,
        a0,
        block.alen as usize,
        b0,
        block.blen as usize,
        o,
    )
}

fn emit_normal(nlines_a: usize, nlines_b: usize, o: CmpOpts, out: &mut dyn Sink) {
    let blocks = unsafe { &*STORE.blocks.get() };
    let nb = unsafe { *STORE.nblocks.get() };
    let mut a = 0usize;
    let mut b = 0usize;
    let mut k = 0usize;
    while k < nb {
        let bl = blocks[k];
        let al = bl.alen as usize;
        let bln = bl.blen as usize;
        if bl.kind == 0 {
            a += al;
            b += bln;
            k += 1;
            continue;
        }
        if o.blank_lines && !significant_change(bl, a, b, o) {
            a += al;
            b += bln;
            k += 1;
            continue;
        }
        if al > 0 && bln > 0 {
            write_range_normal(out, a + 1, al);
            out.write(b"c");
            write_range_normal(out, b + 1, bln);
            out.write(b"\n");
            let mut i = 0usize;
            while i < al {
                line_out(out, b"< ", 0, a + i, o);
                i += 1;
            }
            puts(out, "---\n");
            i = 0;
            while i < bln {
                line_out(out, b"> ", 1, b + i, o);
                i += 1;
            }
        } else if al > 0 {
            write_range_normal(out, a + 1, al);
            out.write(b"d");
            put_u64(out, b as u64);
            out.write(b"\n");
            let mut i = 0usize;
            while i < al {
                line_out(out, b"< ", 0, a + i, o);
                i += 1;
            }
        } else if bln > 0 {
            put_u64(out, a as u64);
            out.write(b"a");
            write_range_normal(out, b + 1, bln);
            out.write(b"\n");
            let mut i = 0usize;
            while i < bln {
                line_out(out, b"> ", 1, b + i, o);
                i += 1;
            }
        }
        a += al;
        b += bln;
        k += 1;
    }
    let _ = nlines_a;
    let _ = nlines_b;
}

fn emit_unified(
    nlines_a: usize,
    nlines_b: usize,
    o: CmpOpts,
    ctx: usize,
    out: &mut dyn Sink,
) {
    let blocks = unsafe { &*STORE.blocks.get() };
    let nb = unsafe { *STORE.nblocks.get() };
    let mut hunks = [Hunk { os: 0, oe: 0, ns: 0, ne: 0 }; MAX_LINES];
    let mut nh = 0usize;
    let mut a = 0usize;
    let mut b = 0usize;
    let mut cur: Option<(usize, usize, usize, usize)> = None;
    let mut k = 0usize;
    while k < nb {
        let bl = blocks[k];
        let al = bl.alen as usize;
        let bln = bl.blen as usize;
        if bl.kind != 0 && !(o.blank_lines && !significant_change(bl, a, b, o)) {
            let sa = a;
            let ea = a + al;
            let sb = b;
            let eb = b + bln;
            match cur {
                None => cur = Some((sa, ea, sb, eb)),
                Some((csa, cea, csb, ceb)) => {
                    let gap_a = sa.saturating_sub(cea);
                    let gap_b = sb.saturating_sub(ceb);
                    if gap_a > 2 * ctx || gap_b > 2 * ctx {
                        if nh < MAX_LINES {
                            hunks[nh] = Hunk {
                                os: csa.saturating_sub(ctx),
                                oe: (cea + ctx).min(nlines_a),
                                ns: csb.saturating_sub(ctx),
                                ne: (ceb + ctx).min(nlines_b),
                            };
                            nh += 1;
                        }
                        cur = Some((sa, ea, sb, eb));
                    } else {
                        cur = Some((csa, ea, csb, eb));
                    }
                }
            }
        }
        a += al;
        b += bln;
        k += 1;
    }
    if let Some((csa, cea, csb, ceb)) = cur {
        if nh < MAX_LINES {
            hunks[nh] = Hunk {
                os: csa.saturating_sub(ctx),
                oe: (cea + ctx).min(nlines_a),
                ns: csb.saturating_sub(ctx),
                ne: (ceb + ctx).min(nlines_b),
            };
            nh += 1;
        }
    }
    let mut hi = 0usize;
    while hi < nh {
        let h = hunks[hi];
        puts(out, "@@ -");
        write_unified_range(out, h.os, h.oe - h.os);
        out.write(b" +");
        write_unified_range(out, h.ns, h.ne - h.ns);
        puts(out, " @@\n");
        let mut a = 0usize;
        let mut b = 0usize;
        let mut k = 0usize;
        while k < nb {
            let bl = blocks[k];
            let al = bl.alen as usize;
            let bln = bl.blen as usize;
            if bl.kind == 0 {
                let s = a.max(h.os);
                let e = (a + al).min(h.oe);
                let mut i = s;
                while i < e {
                    line_out(out, b" ", 0, i, o);
                    i += 1;
                }
            } else {
                let os = a.max(h.os);
                let oe = (a + al).min(h.oe);
                let ns = b.max(h.ns);
                let ne = (b + bln).min(h.ne);
                let mut i = os;
                while i < oe {
                    line_out(out, b"-", 0, i, o);
                    i += 1;
                }
                i = ns;
                while i < ne {
                    line_out(out, b"+", 1, i, o);
                    i += 1;
                }
            }
            a += al;
            b += bln;
            k += 1;
        }
        hi += 1;
    }
}

fn emit_context(
    nlines_a: usize,
    nlines_b: usize,
    o: CmpOpts,
    ctx: usize,
    out: &mut dyn Sink,
) {
    let blocks = unsafe { &*STORE.blocks.get() };
    let nb = unsafe { *STORE.nblocks.get() };
    let mut hunks = [Hunk { os: 0, oe: 0, ns: 0, ne: 0 }; MAX_LINES];
    let mut nh = 0usize;
    let mut a = 0usize;
    let mut b = 0usize;
    let mut cur: Option<(usize, usize, usize, usize)> = None;
    let mut k = 0usize;
    while k < nb {
        let bl = blocks[k];
        let al = bl.alen as usize;
        let bln = bl.blen as usize;
        if bl.kind != 0 && !(o.blank_lines && !significant_change(bl, a, b, o)) {
            let sa = a;
            let ea = a + al;
            let sb = b;
            let eb = b + bln;
            match cur {
                None => cur = Some((sa, ea, sb, eb)),
                Some((csa, cea, csb, ceb)) => {
                    let gap_a = sa.saturating_sub(cea);
                    let gap_b = sb.saturating_sub(ceb);
                    if gap_a > 2 * ctx || gap_b > 2 * ctx {
                        if nh < MAX_LINES {
                            hunks[nh] = Hunk {
                                os: csa.saturating_sub(ctx),
                                oe: (cea + ctx).min(nlines_a),
                                ns: csb.saturating_sub(ctx),
                                ne: (ceb + ctx).min(nlines_b),
                            };
                            nh += 1;
                        }
                        cur = Some((sa, ea, sb, eb));
                    } else {
                        cur = Some((csa, ea, csb, eb));
                    }
                }
            }
        }
        a += al;
        b += bln;
        k += 1;
    }
    if let Some((csa, cea, csb, ceb)) = cur {
        if nh < MAX_LINES {
            hunks[nh] = Hunk {
                os: csa.saturating_sub(ctx),
                oe: (cea + ctx).min(nlines_a),
                ns: csb.saturating_sub(ctx),
                ne: (ceb + ctx).min(nlines_b),
            };
            nh += 1;
        }
    }
    let mut hi = 0usize;
    while hi < nh {
        let h = hunks[hi];
        let mut has_old_change = false;
        let mut has_new_change = false;
        let mut a = 0usize;
        let mut b = 0usize;
        let mut k = 0usize;
        while k < nb {
            let bl = blocks[k];
            let al = bl.alen as usize;
            let bln = bl.blen as usize;
            if bl.kind != 0 {
                if al > 0 && a + al > h.os && a < h.oe {
                    has_old_change = true;
                }
                if bln > 0 && b + bln > h.ns && b < h.ne {
                    has_new_change = true;
                }
            }
            a += al;
            b += bln;
            k += 1;
        }
        puts(out, "***************\n*** ");
        write_ctx_range(out, h.os, h.oe - h.os);
        puts(out, " ****\n");
        if has_old_change {
            let mut a = 0usize;
            let mut k = 0usize;
            while k < nb {
                let bl = blocks[k];
                let al = bl.alen as usize;
                let bln = bl.blen as usize;
                if bl.kind == 0 {
                    let s = a.max(h.os);
                    let e = (a + al).min(h.oe);
                    let mut i = s;
                    while i < e {
                        line_out(out, b"  ", 0, i, o);
                        i += 1;
                    }
                } else {
                    let s = a.max(h.os);
                    let e = (a + al).min(h.oe);
                    let mark: &[u8] = if al > 0 && bln > 0 { b"! " } else { b"- " };
                    let mut i = s;
                    while i < e {
                        line_out(out, mark, 0, i, o);
                        i += 1;
                    }
                }
                a += al;
                k += 1;
            }
        }
        puts(out, "--- ");
        write_ctx_range(out, h.ns, h.ne - h.ns);
        puts(out, " ----\n");
        if has_new_change {
            let mut b = 0usize;
            let mut k = 0usize;
            while k < nb {
                let bl = blocks[k];
                let al = bl.alen as usize;
                let bln = bl.blen as usize;
                if bl.kind == 0 {
                    let s = b.max(h.ns);
                    let e = (b + bln).min(h.ne);
                    let mut i = s;
                    while i < e {
                        line_out(out, b"  ", 1, i, o);
                        i += 1;
                    }
                } else {
                    let s = b.max(h.ns);
                    let e = (b + bln).min(h.ne);
                    let mark: &[u8] = if al > 0 && bln > 0 { b"! " } else { b"+ " };
                    let mut i = s;
                    while i < e {
                        line_out(out, mark, 1, i, o);
                        i += 1;
                    }
                }
                b += bln;
                k += 1;
            }
        }
        hi += 1;
    }
}

fn emit_ed(o: CmpOpts, out: &mut dyn Sink) {
    let blocks = unsafe { &*STORE.blocks.get() };
    let nb = unsafe { *STORE.nblocks.get() };
    /* Gather change blocks first so the script can be emitted bottom-up. */
    let mut idxs = [0usize; MAX_LINES];
    let mut starts_a = [0usize; MAX_LINES];
    let mut starts_b = [0usize; MAX_LINES];
    let mut n = 0usize;
    let mut a = 0usize;
    let mut b = 0usize;
    let mut k = 0usize;
    while k < nb {
        let bl = blocks[k];
        let al = bl.alen as usize;
        let bln = bl.blen as usize;
        if bl.kind != 0 && !(o.blank_lines && !significant_change(bl, a, b, o)) {
            if n < MAX_LINES {
                idxs[n] = k;
                starts_a[n] = a;
                starts_b[n] = b;
                n += 1;
            }
        }
        a += al;
        b += bln;
        k += 1;
    }
    let mut t = n;
    while t > 0 {
        t -= 1;
        let bl = blocks[idxs[t]];
        let al = bl.alen as usize;
        let bln = bl.blen as usize;
        let sa = starts_a[t];
        let sb = starts_b[t];
        if al > 0 && bln > 0 {
            write_range_normal(out, sa + 1, al);
            out.write(b"c\n");
            let mut i = 0usize;
            while i < bln {
                putb(out, line_bytes(1, sb + i, o.strip_cr));
                out.write(b"\n");
                i += 1;
            }
            puts(out, ".\n");
        } else if al > 0 {
            write_range_normal(out, sa + 1, al);
            out.write(b"d\n");
        } else {
            put_u64(out, sa as u64);
            out.write(b"a\n");
            let mut i = 0usize;
            while i < bln {
                putb(out, line_bytes(1, sb + i, o.strip_cr));
                out.write(b"\n");
                i += 1;
            }
            puts(out, ".\n");
        }
    }
}

fn emit_rcs(o: CmpOpts, out: &mut dyn Sink) {
    let blocks = unsafe { &*STORE.blocks.get() };
    let nb = unsafe { *STORE.nblocks.get() };
    let mut a = 0usize;
    let mut b = 0usize;
    let mut k = 0usize;
    while k < nb {
        let bl = blocks[k];
        let al = bl.alen as usize;
        let bln = bl.blen as usize;
        if bl.kind != 0 && !(o.blank_lines && !significant_change(bl, a, b, o)) {
            if al > 0 {
                out.write(b"d");
                put_u64(out, (a + 1) as u64);
                out.write(b" ");
                put_u64(out, al as u64);
                out.write(b"\n");
            }
            if bln > 0 {
                out.write(b"a");
                put_u64(out, (a + al) as u64);
                out.write(b" ");
                put_u64(out, bln as u64);
                out.write(b"\n");
                let mut i = 0usize;
                while i < bln {
                    putb(out, line_bytes(1, b + i, o.strip_cr));
                    if line_nl(1, b + i) {
                        out.write(b"\n");
                    }
                    i += 1;
                }
            }
        }
        a += al;
        b += bln;
        k += 1;
    }
}

fn count_changes(o: CmpOpts) -> usize {
    let blocks = unsafe { &*STORE.blocks.get() };
    let nb = unsafe { *STORE.nblocks.get() };
    let mut n = 0usize;
    let mut a = 0usize;
    let mut b = 0usize;
    let mut k = 0usize;
    while k < nb {
        let bl = blocks[k];
        let al = bl.alen as usize;
        let bln = bl.blen as usize;
        if bl.kind != 0 && !(o.blank_lines && !significant_change(bl, a, b, o)) {
            n += 1;
        }
        a += al;
        b += bln;
        k += 1;
    }
    n
}

/* ---- side-by-side output (sdiff / diff -y) --------------------------- */

#[derive(Clone, Copy)]
struct SideLayout {
    half: usize,
    c2o: usize,
    marker: usize,
    tabsize: usize,
    expand: bool,
    left_column: bool,
    suppress: bool,
}

fn side_layout(o: &Opts) -> SideLayout {
    let width = if o.width == 0 { 130 } else { o.width };
    let tabsize = if o.tabsize == 0 { 8 } else { o.tabsize };
    let expand = o.expand_tabs;
    let t = if expand { 1usize } else { tabsize };
    let t_plus_g = t + 3;
    let unaligned = (width >> 1) + (t_plus_g >> 1) + (width & t_plus_g & 1);
    let off = unaligned - unaligned % t;
    let half = if off <= 3 || width <= off {
        0
    } else {
        let a = off - 3;
        let b = width - off;
        if a < b { a } else { b }
    };
    let c2o = if half != 0 { off } else { width };
    let marker = if half + c2o == 0 { 0 } else { (half + c2o - 1) / 2 };
    SideLayout {
        half,
        c2o,
        marker,
        tabsize,
        expand,
        left_column: o.left_column,
        suppress: o.suppress_common,
    }
}

fn side_tab_from_to(
    out: &mut dyn Sink,
    mut from: usize,
    to: usize,
    tabsize: usize,
    expand: bool,
) -> usize {
    if !expand && tabsize > 0 {
        let mut tab = from + (tabsize - from % tabsize);
        while tab <= to {
            out.write(b"\t");
            from = tab;
            tab += tabsize;
        }
    }
    if from < to {
        const SP: [u8; 64] = [b' '; 64];
        while from < to {
            let mut n = to - from;
            if n > SP.len() {
                n = SP.len();
            }
            out.write(&SP[..n]);
            from += n;
        }
    }
    to
}

fn side_decode_utf8(b: &[u8]) -> Option<(u32, usize)> {
    if b.is_empty() {
        return None;
    }
    let c0 = b[0];
    let n = if c0 < 0x80 {
        1usize
    } else if c0 >= 0xC2 && c0 <= 0xDF {
        2
    } else if c0 >= 0xE0 && c0 <= 0xEF {
        3
    } else if c0 >= 0xF0 && c0 <= 0xF4 {
        4
    } else {
        return None;
    };
    if b.len() < n {
        return None;
    }
    let st = core::str::from_utf8(&b[..n]).ok()?;
    let ch = st.chars().next()?;
    Some((ch as u32, n))
}

fn side_print_half_line(
    out: &mut dyn Sink,
    b: &[u8],
    indent: usize,
    out_bound: usize,
    tabsize: usize,
    expand: bool,
) -> usize {
    let mut in_position = 0usize;
    let mut out_position = 0usize;
    let mut i = 0usize;
    while i < b.len() {
        let c = b[i];
        match c {
            b'\t' => {
                let spaces = if tabsize == 0 { 8 } else { tabsize - in_position % tabsize };
                if in_position == out_position {
                    let tabstop = out_position + spaces;
                    if expand {
                        let mut lim = tabstop;
                        if out_bound < lim {
                            lim = out_bound;
                        }
                        while out_position < lim {
                            out.write(b" ");
                            out_position += 1;
                        }
                    } else if tabstop < out_bound {
                        out_position = tabstop;
                        out.write(b"\t");
                    }
                }
                in_position += spaces;
                i += 1;
            }
            b'\r' => {
                out.write(b"\r");
                side_tab_from_to(out, 0, indent, tabsize, expand);
                in_position = 0;
                out_position = 0;
                i += 1;
            }
            b'\x08' => {
                if in_position != 0 {
                    in_position -= 1;
                    if in_position < out_bound {
                        if out_position <= in_position {
                            while out_position < in_position {
                                out.write(b" ");
                                out_position += 1;
                            }
                        } else {
                            out_position = in_position;
                            out.write(b"\x08");
                        }
                    }
                }
                i += 1;
            }
            b'\n' => return out_position,
            0x0b | 0x0c => {
                if in_position < out_bound {
                    out.write(&[c]);
                }
                i += 1;
            }
            _ => {
                if c >= 0x20 && c < 0x7f {
                    let old = in_position;
                    in_position += 1;
                    if old < out_bound {
                        out_position = in_position;
                        out.write(&[c]);
                    }
                    i += 1;
                } else if let Some((cp, n)) = side_decode_utf8(&b[i..]) {
                    let w = wcwidth(cp) as usize;
                    if w > 0 {
                        in_position += w;
                    }
                    if in_position <= out_bound {
                        out_position = in_position;
                        out.write(&b[i..i + n]);
                    }
                    i += n;
                } else {
                    if in_position < out_bound {
                        out.write(&[c]);
                    }
                    i += 1;
                }
            }
        }
    }
    out_position
}

fn side_emit_line(
    out: &mut dyn Sink,
    lay: &SideLayout,
    left: Option<(usize, usize)>,
    sep: u8,
    right: Option<(usize, usize)>,
    o: CmpOpts,
) {
    let mut col = 0usize;
    let mut put_newline = false;
    if let Some((s, idx)) = left {
        put_newline = line_nl(s, idx);
        let b = line_bytes(s, idx, o.strip_cr);
        col = side_print_half_line(out, b, 0, lay.half, lay.tabsize, lay.expand);
    }
    if sep != b' ' {
        col = side_tab_from_to(out, col, lay.marker, lay.tabsize, lay.expand) + 1;
        let mut ch = sep;
        if sep == b'|' {
            let rnl = match right {
                Some((s, idx)) => line_nl(s, idx),
                None => false,
            };
            if put_newline != rnl {
                ch = if put_newline { b'/' } else { b'\\' };
            }
        }
        out.write(&[ch]);
    }
    if let Some((s, idx)) = right {
        put_newline |= line_nl(s, idx);
        let b = line_bytes(s, idx, o.strip_cr);
        if !b.is_empty() {
            col = side_tab_from_to(out, col, lay.c2o, lay.tabsize, lay.expand);
            side_print_half_line(out, b, col, lay.half, lay.tabsize, lay.expand);
        }
    }
    if put_newline {
        out.write(b"\n");
    }
}

fn side_block_significant(bl: Block, a0: usize, b0: usize, o: CmpOpts) -> bool {
    if bl.kind == 0 {
        return false;
    }
    if !o.blank_lines {
        return true;
    }
    let al = bl.alen as usize;
    let bln = bl.blen as usize;
    let mut i = 0usize;
    while i < al {
        if a0 + i < MAX_LINES && !line_bytes(0, a0 + i, o.strip_cr).is_empty() {
            return true;
        }
        i += 1;
    }
    i = 0;
    while i < bln {
        if b0 + i < MAX_LINES && !line_bytes(1, b0 + i, o.strip_cr).is_empty() {
            return true;
        }
        i += 1;
    }
    false
}

fn side_has_changes(o: CmpOpts) -> bool {
    let blocks = unsafe { &*STORE.blocks.get() };
    let nb = unsafe { *STORE.nblocks.get() };
    let mut a = 0usize;
    let mut b = 0usize;
    let mut k = 0usize;
    while k < nb {
        let bl = blocks[k];
        if side_block_significant(bl, a, b, o) {
            return true;
        }
        a += bl.alen as usize;
        b += bl.blen as usize;
        k += 1;
    }
    false
}

fn side_flush_common(
    out: &mut dyn Sink,
    lay: &SideLayout,
    o: CmpOpts,
    ls: usize,
    lc: usize,
    rs: usize,
    rc: usize,
) {
    if lay.suppress || (lc == 0 && rc == 0) {
        return;
    }
    if !lay.left_column {
        let pair = if lc < rc { lc } else { rc };
        let mut i = 0usize;
        while i < pair {
            side_emit_line(out, lay, Some((0, ls + i)), b' ', Some((1, rs + i)), o);
            i += 1;
        }
        i = pair;
        while i < rc {
            side_emit_line(out, lay, None, b')', Some((1, rs + i)), o);
            i += 1;
        }
        i = pair;
        while i < lc {
            side_emit_line(out, lay, Some((0, ls + i)), b'(', None, o);
            i += 1;
        }
    } else {
        let mut i = 0usize;
        while i < lc {
            side_emit_line(out, lay, Some((0, ls + i)), b'(', None, o);
            i += 1;
        }
    }
}

fn emit_side_by_side(nlines_a: usize, nlines_b: usize, o: CmpOpts, opts: &Opts, out: &mut dyn Sink) {
    let lay = side_layout(opts);
    let blocks = unsafe { &*STORE.blocks.get() };
    let nb = unsafe { *STORE.nblocks.get() };
    let mut a = 0usize;
    let mut b = 0usize;
    let mut run = false;
    let mut ls = 0usize;
    let mut lc = 0usize;
    let mut rs = 0usize;
    let mut rc = 0usize;
    let mut k = 0usize;
    while k < nb {
        let bl = blocks[k];
        let al = bl.alen as usize;
        let bln = bl.blen as usize;
        if !side_block_significant(bl, a, b, o) {
            if !run {
                run = true;
                ls = a;
                lc = 0;
                rs = b;
                rc = 0;
            }
            lc += al;
            rc += bln;
        } else {
            if run {
                side_flush_common(out, &lay, o, ls, lc, rs, rc);
                run = false;
            }
            let pair = if al < bln { al } else { bln };
            let mut i = 0usize;
            while i < pair {
                side_emit_line(out, &lay, Some((0, a + i)), b'|', Some((1, b + i)), o);
                i += 1;
            }
            i = pair;
            while i < bln {
                side_emit_line(out, &lay, None, b'>', Some((1, b + i)), o);
                i += 1;
            }
            i = pair;
            while i < al {
                side_emit_line(out, &lay, Some((0, a + i)), b'<', None, o);
                i += 1;
            }
        }
        a += al;
        b += bln;
        k += 1;
    }
    if run {
        side_flush_common(out, &lay, o, ls, lc, rs, rc);
    }
    let _ = nlines_a;
    let _ = nlines_b;
}

fn same_bytes(side_info: &[BufInfo; 2]) -> bool {
    if side_info[0].len != side_info[1].len {
        return false;
    }
    let n = side_info[0].len;
    if n == 0 {
        return true;
    }
    let pa = STORE.a_data.get() as *const u8;
    let pb = STORE.b_data.get() as *const u8;
    let mut i = 0usize;
    while i < n {
        if unsafe { *pa.add(i) } != unsafe { *pb.add(i) } {
            return false;
        }
        i += 1;
    }
    true
}

fn compare_pair(
    shell: &mut Shell,
    name1: &[u8],
    name2: &[u8],
    opts: &Opts,
    stdin: &mut Stdin,
    out: &mut dyn Sink,
    missing1: bool,
    missing2: bool,
    in_dir: bool,
) -> i32 {
    let both_stdin_side = name1 == b"-" && name2 == b"-" && opts.mode == Mode::SideBySide;
    let info1 = load_side(0, shell, name1, stdin, missing1, out);
    let info2 = if both_stdin_side {
        match info1 {
            Some(i1) => {
                let pa = data_ptr(0);
                let pb = data_ptr(1);
                let mut cp = 0usize;
                while cp < i1.len {
                    unsafe { *pb.add(cp) = *pa.add(cp); }
                    cp += 1;
                }
                Some(parse_lines(1, i1.len))
            }
            None => None,
        }
    } else {
        load_side(1, shell, name2, stdin, missing2, out)
    };
    if info1.is_none() || info2.is_none() {
        return 2;
    }
    let info1 = info1.unwrap();
    let info2 = info2.unwrap();
    let infos = [info1, info2];
    let lab1 = if opts.nlabels >= 1 { opts.labels[0] } else { None };
    let lab2 = if opts.nlabels >= 2 { opts.labels[1] } else { None };
    let mut cmp = opts.cmp;
    cmp.ed_nl = opts.mode == Mode::Ed;
    let ed_missing = opts.mode == Mode::Ed
        && ((info1.len > 0 && info1.nlines > 0 && !line_nl(0, info1.nlines - 1))
            || (info2.len > 0 && info2.nlines > 0 && !line_nl(1, info2.nlines - 1)));
    let binary = (info1.binary || info2.binary) && !cmp.text;
    if binary {
        if same_bytes(&infos) {
            if opts.report_same {
                puts(out, "Files ");
                putb(out, name1);
                puts(out, " and ");
                putb(out, name2);
                puts(out, " are identical\n");
            }
            return 0;
        }
        if opts.brief {
            puts(out, "Files ");
            putb(out, name1);
            puts(out, " and ");
            putb(out, name2);
            puts(out, " differ\n");
            return 1;
        }
        if in_dir && !opts.brief {
            write_dir_header(opts, name1, name2, out);
        }
        puts(out, "Binary files ");
        putb(out, name1);
        puts(out, " and ");
        putb(out, name2);
        puts(out, " differ\n");
        return 1;
    }
    if same_bytes(&infos) && (opts.mode != Mode::SideBySide || opts.brief) {
        if opts.mode == Mode::Ed && name1 != name2 && ed_missing {
            if info1.len > 0 && info1.nlines > 0 && !line_nl(0, info1.nlines - 1) {
                puts(out, "diff: ");
                putb(out, lab1.unwrap_or(name1));
                puts(out, ": No newline at end of file\n\n");
            }
            if info2.len > 0 && info2.nlines > 0 && !line_nl(1, info2.nlines - 1) {
                puts(out, "diff: ");
                putb(out, lab2.unwrap_or(name2));
                puts(out, ": No newline at end of file\n\n");
            }
            return 2;
        }
        if opts.report_same {
            puts(out, "Files ");
            putb(out, name1);
            puts(out, " and ");
            putb(out, name2);
            puts(out, " are identical\n");
        }
        return 0;
    }
    let horizon = if opts.mode == Mode::Unified || opts.mode == Mode::Context {
        opts.context
    } else {
        0
    };
    compute_diff(info1.nlines, info2.nlines, cmp, horizon);
    if unsafe { *STORE.ovf.get() } {
        puts(out, "diff: edit script too large for nsh diff buffer\n");
        return 2;
    }
    if opts.brief {
        puts(out, "Files ");
        putb(out, name1);
        puts(out, " and ");
        putb(out, name2);
        puts(out, " differ\n");
        return 1;
    }
    if opts.mode == Mode::SideBySide {
        if in_dir && !opts.brief {
            write_dir_header(opts, name1, name2, out);
        }
        let differs = side_has_changes(cmp);
        emit_side_by_side(info1.nlines, info2.nlines, cmp, opts, out);
        return if differs { 1 } else { 0 };
    }
    let changes = count_changes(cmp);
    if changes == 0 {
        if opts.mode == Mode::Ed && ed_missing {
            if info1.len > 0 && info1.nlines > 0 && !line_nl(0, info1.nlines - 1) {
                puts(out, "diff: ");
                putb(out, lab1.unwrap_or(name1));
                puts(out, ": No newline at end of file\n\n");
            }
            if info2.len > 0 && info2.nlines > 0 && !line_nl(1, info2.nlines - 1) {
                puts(out, "diff: ");
                putb(out, lab2.unwrap_or(name2));
                puts(out, ": No newline at end of file\n\n");
            }
            return 2;
        }
        if opts.report_same {
            puts(out, "Files ");
            putb(out, name1);
            puts(out, " and ");
            putb(out, name2);
            puts(out, " are identical\n");
        }
        return 0;
    }
    if in_dir && !opts.brief {
        write_dir_header(opts, name1, name2, out);
    }
    match opts.mode {
        Mode::Normal => emit_normal(info1.nlines, info2.nlines, cmp, out),
        Mode::Unified => {
            header_line(out, b"---", name1, lab1, true);
            header_line(out, b"+++", name2, lab2, true);
            emit_unified(info1.nlines, info2.nlines, cmp, opts.context, out);
        }
        Mode::Context => {
            header_line(out, b"***", name1, lab1, false);
            header_line(out, b"---", name2, lab2, false);
            emit_context(info1.nlines, info2.nlines, cmp, opts.context, out);
        }
        Mode::Ed => emit_ed(cmp, out),
        Mode::Rcs => emit_rcs(cmp, out),
        Mode::SideBySide => emit_side_by_side(info1.nlines, info2.nlines, cmp, opts, out),
    }
    if opts.mode == Mode::Ed && ed_missing {
        if info1.len > 0 && info1.nlines > 0 && !line_nl(0, info1.nlines - 1) {
            puts(out, "diff: ");
            putb(out, lab1.unwrap_or(name1));
            puts(out, ": No newline at end of file\n\n");
        }
        if info2.len > 0 && info2.nlines > 0 && !line_nl(1, info2.nlines - 1) {
            puts(out, "diff: ");
            putb(out, lab2.unwrap_or(name2));
            puts(out, ": No newline at end of file\n\n");
        }
        return 2;
    }
    1
}

/* ---- directories ------------------------------------------------------ */

fn join_path(out: &mut [u8; PATH_MAX], base: &[u8], name: &[u8]) -> usize {
    let mut n = 0usize;
    let mut i = 0usize;
    while i < base.len() {
        if n >= PATH_MAX - 1 {
            return 0;
        }
        out[n] = base[i];
        n += 1;
        i += 1;
    }
    if n > 0 && out[n - 1] != b'/' {
        if n >= PATH_MAX - 1 {
            return 0;
        }
        out[n] = b'/';
        n += 1;
    }
    i = 0;
    while i < name.len() {
        if n >= PATH_MAX - 1 {
            return 0;
        }
        out[n] = name[i];
        n += 1;
        i += 1;
    }
    n
}

fn glob_match(pat: &[u8], s: &[u8]) -> bool {
    let mut pi = 0usize;
    let mut si = 0usize;
    let mut star_p = usize::MAX;
    let mut star_s = 0usize;
    while si < s.len() {
        if pi < pat.len() && pat[pi] == b'*' {
            star_p = pi;
            star_s = si;
            pi += 1;
        } else if pi < pat.len() && pat[pi] == b'?' {
            pi += 1;
            si += 1;
        } else if pi < pat.len() && pat[pi] == b'[' {
            let mut j = pi + 1;
            let neg = j < pat.len() && (pat[j] == b'!' || pat[j] == b'^');
            if neg {
                j += 1;
            }
            let mut matched = false;
            let mut first = true;
            while j < pat.len() && (first || pat[j] != b']') {
                first = false;
                if j + 2 < pat.len() && pat[j + 1] == b'-' && pat[j + 2] != b']' {
                    if s[si] >= pat[j] && s[si] <= pat[j + 2] {
                        matched = true;
                    }
                    j += 3;
                } else {
                    if s[si] == pat[j] {
                        matched = true;
                    }
                    j += 1;
                }
            }
            if j < pat.len() && pat[j] == b']' && (matched != neg) {
                pi = j + 1;
                si += 1;
            } else if star_p != usize::MAX {
                star_s += 1;
                si = star_s;
                pi = star_p + 1;
            } else {
                return false;
            }
        } else if pi < pat.len() && pat[pi] == b'\\' && pi + 1 < pat.len() {
            if s[si] == pat[pi + 1] {
                pi += 2;
                si += 1;
            } else if star_p != usize::MAX {
                star_s += 1;
                si = star_s;
                pi = star_p + 1;
            } else {
                return false;
            }
        } else if pi < pat.len() && pat[pi] == s[si] {
            pi += 1;
            si += 1;
        } else if star_p != usize::MAX {
            star_s += 1;
            si = star_s;
            pi = star_p + 1;
        } else {
            return false;
        }
    }
    while pi < pat.len() && pat[pi] == b'*' {
        pi += 1;
    }
    pi == pat.len()
}

fn excluded(name: &[u8], opts: &Opts) -> bool {
    let mut i = 0usize;
    while i < opts.nexcludes {
        if glob_match(opts.excludes[i], name) {
            return true;
        }
        i += 1;
    }
    false
}

fn snap_copy_name(slot: usize, name: &[u8], mode: u16) -> bool {
    let snaps = unsafe { &mut *DIRS.snaps.get() };
    let names = unsafe { &mut *DIRS.names.get() };
    let arena = unsafe { &mut *DIRS.arena.get() };
    let sn = &mut snaps[slot];
    if sn.n >= DIR_MAX || sn.used + name.len() > DIR_ARENA || name.len() > 255 {
        return false;
    }
    let off = sn.used;
    let mut i = 0usize;
    while i < name.len() {
        arena[slot][off + i] = name[i];
        i += 1;
    }
    names[slot][sn.n] = DName { off: off as u32, len: name.len() as u16, mode };
    sn.n += 1;
    sn.used += name.len();
    true
}

fn snap_name(slot: usize, idx: usize) -> DName {
    unsafe {
        let names = &*DIRS.names.get();
        names[slot][idx]
    }
}

fn snap_bytes(slot: usize, dn: DName) -> &'static [u8] {
    unsafe {
        let arena = &*DIRS.arena.get();
        core::slice::from_raw_parts(arena[slot].as_ptr().add(dn.off as usize), dn.len as usize)
    }
}

fn snap_cmp(slot: usize, i: usize, j: usize) -> core::cmp::Ordering {
    let a = snap_name(slot, i);
    let b = snap_name(slot, j);
    let ab = snap_bytes(slot, a);
    let bb = snap_bytes(slot, b);
    ab.cmp(bb)
}

fn read_dir_slot(
    slot: usize,
    shell: &Shell,
    display: &[u8],
    out: &mut dyn Sink,
) -> bool {
    let mut abs = [0u8; PATH_MAX];
    let n = shell.abs_path(display, &mut abs);
    if n == 0 {
        diag(out, display, "No such file or directory");
        return false;
    }
    let Some(fd) = fs::opendir(to_str(&abs[..n])) else {
        diag(out, display, "Permission denied");
        return false;
    };
    unsafe {
        let snaps = &mut *DIRS.snaps.get();
        snaps[slot] = DirSnap { n: 0, used: 0 };
    }
    let mut bad = false;
    loop {
        match fs::readdir(fd) {
            Some(Some(e)) => {
                let nb = e.name().as_bytes();
                if nb == b"." || nb == b".." {
                    continue;
                }
                if !snap_copy_name(slot, nb, e.mode) {
                    bad = true;
                    break;
                }
            }
            Some(None) => break,
            None => {
                bad = true;
                break;
            }
        }
    }
    fs::close(fd);
    if bad {
        puts(out, "diff: directory listing too large for nsh diff: ");
        putb(out, display);
        out.write(b"\n");
        return false;
    }
    /* insertion sort by name */
    let n = unsafe { (*DIRS.snaps.get())[slot].n };
    let mut i = 1usize;
    while i < n {
        let mut j = i;
        while j > 0 && snap_cmp(slot, j - 1, j) == core::cmp::Ordering::Greater {
            unsafe {
                let names = &mut *DIRS.names.get();
                let tmp = names[slot][j - 1];
                names[slot][j - 1] = names[slot][j];
                names[slot][j] = tmp;
            }
            j -= 1;
        }
        i += 1;
    }
    true
}

fn entry_skipped(slot: usize, idx: usize, opts: &Opts) -> bool {
    let dn = snap_name(slot, idx);
    let nb = snap_bytes(slot, dn);
    if excluded(nb, opts) {
        return true;
    }
    if let Some(start) = opts.starting {
        if nb < start {
            return true;
        }
    }
    false
}

fn compare_dirs(
    shell: &mut Shell,
    p1: &[u8],
    p2: &[u8],
    depth: usize,
    opts: &Opts,
    stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    if depth >= DIR_DEPTH {
        puts(out, "diff: directory recursion too deep for nsh diff\n");
        return 2;
    }
    let slot1 = depth * 2;
    let slot2 = depth * 2 + 1;
    if !read_dir_slot(slot1, shell, p1, out) {
        return 2;
    }
    if !read_dir_slot(slot2, shell, p2, out) {
        return 2;
    }
    let n1 = unsafe { (*DIRS.snaps.get())[slot1].n };
    let n2 = unsafe { (*DIRS.snaps.get())[slot2].n };
    let mut i = 0usize;
    let mut j = 0usize;
    let mut status = 0i32;
    let mut err = false;
    let mut path1 = [0u8; PATH_MAX];
    let mut path2 = [0u8; PATH_MAX];
    loop {
        while i < n1 && entry_skipped(slot1, i, opts) {
            i += 1;
        }
        while j < n2 && entry_skipped(slot2, j, opts) {
            j += 1;
        }
        if i >= n1 && j >= n2 {
            break;
        }
        let dn1 = if i < n1 { snap_name(slot1, i) } else { DName { off: 0, len: 0, mode: 0 } };
        let dn2 = if j < n2 { snap_name(slot2, j) } else { DName { off: 0, len: 0, mode: 0 } };
        let b1 = if i < n1 { snap_bytes(slot1, dn1) } else { b"" };
        let b2 = if j < n2 { snap_bytes(slot2, dn2) } else { b"" };
        if i < n1 && (j >= n2 || b1 < b2) {
            /* only in p1 */
            if opts.new_file && dn1.mode != fs::MODE_DIR {
                let l1 = join_path(&mut path1, p1, b1);
                let l2 = join_path(&mut path2, p2, b1);
                if l1 == 0 || l2 == 0 {
                    puts(out, "diff: path too long\n");
                    err = true;
                } else {
                    let r = compare_pair(
                        shell, &path1[..l1], &path2[..l2], opts, stdin, out,
                        false, true, true,
                    );
                    if r == 2 { err = true; } else if r == 1 { status = 1; }
                }
            } else {
                puts(out, "Only in ");
                putb(out, p1);
                puts(out, ": ");
                putb(out, b1);
                out.write(b"\n");
                status = 1;
            }
            i += 1;
        } else if j < n2 && (i >= n1 || b2 < b1) {
            if (opts.new_file || opts.unidir_new) && dn2.mode != fs::MODE_DIR {
                let l1 = join_path(&mut path1, p1, b2);
                let l2 = join_path(&mut path2, p2, b2);
                if l1 == 0 || l2 == 0 {
                    puts(out, "diff: path too long\n");
                    err = true;
                } else {
                    let r = compare_pair(
                        shell, &path1[..l1], &path2[..l2], opts, stdin, out,
                        true, false, true,
                    );
                    if r == 2 { err = true; } else if r == 1 { status = 1; }
                }
            } else {
                puts(out, "Only in ");
                putb(out, p2);
                puts(out, ": ");
                putb(out, b2);
                out.write(b"\n");
                status = 1;
            }
            j += 1;
        } else {
            let l1 = join_path(&mut path1, p1, b1);
            let l2 = join_path(&mut path2, p2, b2);
            if l1 == 0 || l2 == 0 {
                puts(out, "diff: path too long\n");
                err = true;
                break;
            }
            let is_dir1 = dn1.mode == fs::MODE_DIR;
            let is_dir2 = dn2.mode == fs::MODE_DIR;
            if is_dir1 && is_dir2 {
                if opts.recursive {
                    let r = compare_dirs(
                        shell, &path1[..l1], &path2[..l2], depth + 1, opts, stdin, out,
                    );
                    if r == 2 { err = true; } else if r == 1 { status = 1; }
                } else {
                    puts(out, "Common subdirectories: ");
                    putb(out, &path1[..l1]);
                    puts(out, " and ");
                    putb(out, &path2[..l2]);
                    out.write(b"\n");
                    status = 1;
                }
            } else if is_dir1 != is_dir2 {
                puts(out, "File ");
                if is_dir1 {
                    putb(out, &path1[..l1]);
                    puts(out, " is a directory while file ");
                    putb(out, &path2[..l2]);
                    puts(out, " is a regular file\n");
                } else {
                    putb(out, &path2[..l2]);
                    puts(out, " is a directory while file ");
                    putb(out, &path1[..l1]);
                    puts(out, " is a regular file\n");
                }
                status = 1;
            } else {
                let r = compare_pair(
                    shell, &path1[..l1], &path2[..l2], opts, stdin, out,
                    false, false, true,
                );
                if r == 2 { err = true; } else if r == 1 { status = 1; }
            }
            i += 1;
            j += 1;
        }
    }
    if err { 2 } else { status }
}

/* ---- GNU diff 3.8 long options --------------------------------------- */
/* Sorted by long name so ambiguous-prefix listings match GNU diff.  Hidden
 * options are included because getopt_long counts them when deciding whether
 * a prefix is ambiguous. */
const DL_NORMAL: u8 = 1;
const DL_BRIEF: u8 = 2;
const DL_REPORT_SAME: u8 = 3;
const DL_UNIFIED: u8 = 4;
const DL_CONTEXT: u8 = 5;
const DL_ED: u8 = 6;
const DL_RCS: u8 = 7;
const DL_LABEL: u8 = 8;
const DL_SIDE: u8 = 9;
const DL_WIDTH: u8 = 10;
const DL_LEFT: u8 = 11;
const DL_SUPPRESS_COMMON: u8 = 12;
const DL_EXPAND_TABS: u8 = 13;
const DL_TABSIZE: u8 = 14;
const DL_RECURSIVE: u8 = 15;
const DL_NEW_FILE: u8 = 16;
const DL_UNIDIR_NEW: u8 = 17;
const DL_EXCLUDE: u8 = 18;
const DL_EXCLUDE_FROM: u8 = 19;
const DL_STARTING: u8 = 20;
const DL_IGNORE_CASE: u8 = 21;
const DL_IGNORE_TAB: u8 = 22;
const DL_IGNORE_TRAIL: u8 = 23;
const DL_IGNORE_SPACE: u8 = 24;
const DL_IGNORE_ALL: u8 = 25;
const DL_IGNORE_BLANK: u8 = 26;
const DL_TEXT: u8 = 27;
const DL_STRIP_CR: u8 = 28;
const DL_MINIMAL: u8 = 29;
const DL_HELP: u8 = 30;
const DL_VERSION: u8 = 31;
const DL_UNSUP_ARG: u8 = 40;
const DL_UNSUP_NOARG: u8 = 41;
const DL_UNSUP_OPT: u8 = 42;

const DIFF_LONG_OPTS: &[(&[u8], u8)] = &[
    (b"brief", DL_BRIEF),
    (b"changed-group-format", DL_UNSUP_ARG),
    (b"color", DL_UNSUP_OPT),
    (b"context", DL_CONTEXT),
    (b"ed", DL_ED),
    (b"exclude", DL_EXCLUDE),
    (b"exclude-from", DL_EXCLUDE_FROM),
    (b"expand-tabs", DL_EXPAND_TABS),
    (b"forward-ed", DL_UNSUP_NOARG),
    (b"from-file", DL_UNSUP_ARG),
    (b"help", DL_HELP),
    (b"horizon-lines", DL_UNSUP_ARG),
    (b"ifdef", DL_UNSUP_ARG),
    (b"ignore-all-space", DL_IGNORE_ALL),
    (b"ignore-blank-lines", DL_IGNORE_BLANK),
    (b"ignore-case", DL_IGNORE_CASE),
    (b"ignore-file-name-case", DL_UNSUP_NOARG),
    (b"ignore-matching-lines", DL_UNSUP_ARG),
    (b"ignore-space-change", DL_IGNORE_SPACE),
    (b"ignore-tab-expansion", DL_IGNORE_TAB),
    (b"ignore-trailing-space", DL_IGNORE_TRAIL),
    (b"inhibit-hunk-merge", DL_UNSUP_NOARG),
    (b"initial-tab", DL_UNSUP_NOARG),
    (b"label", DL_LABEL),
    (b"left-column", DL_LEFT),
    (b"line-format", DL_UNSUP_ARG),
    (b"minimal", DL_MINIMAL),
    (b"new-file", DL_NEW_FILE),
    (b"new-group-format", DL_UNSUP_ARG),
    (b"new-line-format", DL_UNSUP_ARG),
    (b"no-dereference", DL_UNSUP_NOARG),
    (b"no-ignore-file-name-case", DL_UNSUP_NOARG),
    (b"normal", DL_NORMAL),
    (b"old-group-format", DL_UNSUP_ARG),
    (b"old-line-format", DL_UNSUP_ARG),
    (b"paginate", DL_UNSUP_NOARG),
    (b"palette", DL_UNSUP_ARG),
    (b"rcs", DL_RCS),
    (b"recursive", DL_RECURSIVE),
    (b"report-identical-files", DL_REPORT_SAME),
    (b"sdiff-merge-assist", DL_UNSUP_NOARG),
    (b"show-c-function", DL_UNSUP_NOARG),
    (b"show-function-line", DL_UNSUP_ARG),
    (b"side-by-side", DL_SIDE),
    (b"speed-large-files", DL_UNSUP_NOARG),
    (b"starting-file", DL_STARTING),
    (b"strip-trailing-cr", DL_STRIP_CR),
    (b"suppress-blank-empty", DL_UNSUP_NOARG),
    (b"suppress-common-lines", DL_SUPPRESS_COMMON),
    (b"tabsize", DL_TABSIZE),
    (b"text", DL_TEXT),
    (b"to-file", DL_UNSUP_ARG),
    (b"unchanged-group-format", DL_UNSUP_ARG),
    (b"unchanged-line-format", DL_UNSUP_ARG),
    (b"unidirectional-new-file", DL_UNIDIR_NEW),
    (b"unified", DL_UNIFIED),
    (b"version", DL_VERSION),
    (b"width", DL_WIDTH),
];

/* 0 = no argument, 1 = required argument, 2 = optional (`=ARG` only). */
fn diff_long_arg(id: u8) -> u8 {
    match id {
        DL_LABEL | DL_EXCLUDE | DL_EXCLUDE_FROM | DL_STARTING | DL_WIDTH
        | DL_TABSIZE | DL_UNSUP_ARG => 1,
        DL_UNIFIED | DL_CONTEXT | DL_UNSUP_OPT => 2,
        _ => 0,
    }
}

/* ---- command entry ---------------------------------------------------- */

pub(super) fn cmd_diff(
    shell: &mut Shell,
    cmd: &Cmd,
    stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    let mut opts = Opts {
        mode: Mode::Normal,
        context: 3,
        brief: false,
        report_same: false,
        labels: [None, None],
        nlabels: 0,
        recursive: false,
        new_file: false,
        unidir_new: false,
        excludes: [b""; MAX_EXCLUDES],
        nexcludes: 0,
        starting: None,
        width: 0,
        tabsize: 0,
        expand_tabs: false,
        left_column: false,
        suppress_common: false,
        cmp: CmpOpts {
            icase: false,
            tab_exp: false,
            trail_space: false,
            space_change: false,
            all_space: false,
            blank_lines: false,
            text: false,
            strip_cr: false,
            minimal: false,
            ed_nl: false,
        },
        disp: [b""; MAX_DISP],
        ndisp: 0,
    };
    let mut operands: [usize; 4] = [0; 4];
    let mut nops = 0usize;
    let mut only_operands = false;
    let mut i = 1usize;
    while i < cmd.argc {
        let a = cmd.argv[i];
        if !only_operands && a == b"--" {
            only_operands = true;
            i += 1;
            continue;
        }
        if !only_operands && a.len() >= 2 && a[0] == b'-' && a[1] == b'-' {
            add_disp(&mut opts, a);
            let (id, eqval, cname) = match super::cmds::long_opt_table_p(
                "diff", a, DIFF_LONG_OPTS, out,
            ) {
                Ok(v) => v,
                Err(()) => return 2,
            };
            let akind = diff_long_arg(id);
            if akind == 0 && eqval.is_some() {
                puts(out, "diff: option '--"); putb(out, cname);
                puts(out, "' doesn't allow an argument\n");
                puts(out, "diff: "); putb(out, DIFF_TRY);
                return 2;
            }
            let mut val_opt: Option<&[u8]> = eqval;
            if akind == 1 && val_opt.is_none() {
                if i + 1 < cmd.argc { i += 1; val_opt = Some(cmd.argv[i]); }
                else {
                    puts(out, "diff: option '--"); putb(out, cname);
                    puts(out, "' requires an argument\n");
                    puts(out, "diff: "); putb(out, DIFF_TRY);
                    return 2;
                }
            }
            if id == DL_UNSUP_ARG || id == DL_UNSUP_NOARG || id == DL_UNSUP_OPT {
                puts(out, "diff: option '--"); putb(out, cname);
                puts(out, "' is not supported in nsh\n");
                return 2;
            }
            match id {
                DL_HELP => { putb(out, DIFF_HELP); return 0; }
                DL_VERSION => { puts(out, "diff (Novus OS nsh) 1.0\n"); return 0; }
                DL_NORMAL => opts.mode = Mode::Normal,
                DL_BRIEF => opts.brief = true,
                DL_REPORT_SAME => opts.report_same = true,
                DL_ED => opts.mode = Mode::Ed,
                DL_RCS => opts.mode = Mode::Rcs,
                DL_RECURSIVE => opts.recursive = true,
                DL_NEW_FILE => opts.new_file = true,
                DL_UNIDIR_NEW => opts.unidir_new = true,
                DL_IGNORE_CASE => opts.cmp.icase = true,
                DL_IGNORE_TAB => opts.cmp.tab_exp = true,
                DL_IGNORE_TRAIL => opts.cmp.trail_space = true,
                DL_IGNORE_SPACE => opts.cmp.space_change = true,
                DL_IGNORE_ALL => opts.cmp.all_space = true,
                DL_IGNORE_BLANK => opts.cmp.blank_lines = true,
                DL_TEXT => opts.cmp.text = true,
                DL_STRIP_CR => opts.cmp.strip_cr = true,
                DL_MINIMAL => opts.cmp.minimal = true,
                DL_SIDE => opts.mode = Mode::SideBySide,
                DL_LEFT => opts.left_column = true,
                DL_SUPPRESS_COMMON => opts.suppress_common = true,
                DL_EXPAND_TABS => opts.expand_tabs = true,
                DL_WIDTH => {
                    let v = val_opt.unwrap();
                    match sdiff_num(v) {
                        Some(n) if n > 0 => opts.width = n,
                        _ => { sdiff_invalid_num(out, b"width", v); return 2; }
                    }
                }
                DL_TABSIZE => {
                    let v = val_opt.unwrap();
                    match sdiff_num(v) {
                        Some(n) if n > 0 => opts.tabsize = n,
                        _ => { sdiff_invalid_num(out, b"tabsize", v); return 2; }
                    }
                }
                DL_UNIFIED => {
                    opts.mode = Mode::Unified;
                    match eqval {
                        Some(v) => match parse_opt_num(v, b"context length", out) {
                            Some(n) => opts.context = n,
                            None => return 2,
                        },
                        None => opts.context = 3,
                    }
                }
                DL_CONTEXT => {
                    opts.mode = Mode::Context;
                    match eqval {
                        Some(v) => match parse_opt_num(v, b"context length", out) {
                            Some(n) => opts.context = n,
                            None => return 2,
                        },
                        None => opts.context = 3,
                    }
                }
                DL_LABEL => {
                    let val = val_opt.unwrap();
                    if opts.nlabels < 2 {
                        opts.labels[opts.nlabels] = Some(val);
                        opts.nlabels += 1;
                    }
                }
                DL_EXCLUDE => {
                    let val = val_opt.unwrap();
                    if opts.nexcludes < MAX_EXCLUDES {
                        opts.excludes[opts.nexcludes] = val;
                        opts.nexcludes += 1;
                    }
                }
                DL_EXCLUDE_FROM => {
                    let val = val_opt.unwrap();
                    let mut pathbuf = [0u8; PATH_MAX];
                    let plen = val.len().min(PATH_MAX - 1);
                    let mut q = 0usize;
                    while q < plen { pathbuf[q] = val[q]; q += 1; }
                    if !load_patterns(&pathbuf[..plen], shell, &mut opts, out) { return 2; }
                }
                DL_STARTING => opts.starting = Some(val_opt.unwrap()),
                _ => return 2,
            }
            i += 1;
            continue;
        }
        if !only_operands && a.len() >= 2 && a[0] == b'-' {
            add_disp(&mut opts, a);
            let mut k = 1usize;
            let mut used_next = false;
            while k < a.len() {
                let c = a[k];
                match c {
                    b'q' => { opts.brief = true; k += 1; }
                    b's' => { opts.report_same = true; k += 1; }
                    b'r' => { opts.recursive = true; k += 1; }
                    b'N' => { opts.new_file = true; k += 1; }
                    b'a' => { opts.cmp.text = true; k += 1; }
                    b'i' => { opts.cmp.icase = true; k += 1; }
                    b'E' => { opts.cmp.tab_exp = true; k += 1; }
                    b'Z' => { opts.cmp.trail_space = true; k += 1; }
                    b'b' => { opts.cmp.space_change = true; k += 1; }
                    b'w' => { opts.cmp.all_space = true; k += 1; }
                    b'B' => { opts.cmp.blank_lines = true; k += 1; }
                    b'e' => { opts.mode = Mode::Ed; k += 1; }
                    b'n' => { opts.mode = Mode::Rcs; k += 1; }
                    b'y' => { opts.mode = Mode::SideBySide; k += 1; }
                    b't' => { opts.expand_tabs = true; k += 1; }
                    b'd' => { opts.cmp.minimal = true; k += 1; }
                    b'v' => { puts(out, "diff (Novus OS nsh) 1.0\n"); return 0; }
                    b'p' | b'T' | b'l' => {
                        puts(out, "diff: option '-"); out.write(&[c]);
                        puts(out, "' is not supported in nsh\n");
                        return 2;
                    }
                    b'F' | b'I' | b'D' => {
                        puts(out, "diff: option '-"); out.write(&[c]);
                        puts(out, "' is not supported in nsh\n");
                        return 2;
                    }
                    b'W' => {
                        let val: &[u8] = if k + 1 < a.len() {
                            &a[k + 1..]
                        } else if i + 1 < cmd.argc {
                            used_next = true;
                            cmd.argv[i + 1]
                        } else {
                            puts(out, "diff: option requires an argument -- 'W'\n");
                            puts(out, "diff: "); putb(out, DIFF_TRY);
                            return 2;
                        };
                        match sdiff_num(val) {
                            Some(n) if n > 0 => opts.width = n,
                            _ => { sdiff_invalid_num(out, b"width", val); return 2; }
                        }
                        k = a.len();
                    }
                    b'u' | b'c' => {
                        opts.mode = if c == b'u' { Mode::Unified } else { Mode::Context };
                        opts.context = 3;
                        k += 1;
                        /* -u5 / -c5 attached numeric context */
                        if k < a.len() {
                            let rest = &a[k..];
                            let mut all_digit = !rest.is_empty();
                            let mut t = 0usize;
                            while t < rest.len() {
                                if rest[t] < b'0' || rest[t] > b'9' {
                                    all_digit = false;
                                    break;
                                }
                                t += 1;
                            }
                            if all_digit {
                                match parse_opt_num(rest, b"context length", out) {
                                    Some(v) => { opts.context = v; k = a.len(); }
                                    None => return 2,
                                }
                            }
                        }
                    }
                    b'U' | b'C' => {
                        opts.mode = if c == b'U' { Mode::Unified } else { Mode::Context };
                        let val: &[u8] = if k + 1 < a.len() {
                            &a[k + 1..]
                        } else if i + 1 < cmd.argc {
                            used_next = true;
                            cmd.argv[i + 1]
                        } else {
                            puts(out, "diff: option requires an argument -- '");
                            out.write(&[c]);
                            puts(out, "'\n");
                            puts(out, "diff: ");
                            putb(out, DIFF_TRY);
                            return 2;
                        };
                        match parse_opt_num(val, b"context length", out) {
                            Some(v) => opts.context = v,
                            None => return 2,
                        }
                        k = a.len();
                    }
                    b'x' | b'X' | b'S' => {
                        let val: &[u8] = if k + 1 < a.len() {
                            &a[k + 1..]
                        } else if i + 1 < cmd.argc {
                            used_next = true;
                            cmd.argv[i + 1]
                        } else {
                            puts(out, "diff: option requires an argument -- '");
                            out.write(&[c]);
                            puts(out, "'\n");
                            puts(out, "diff: ");
                            putb(out, DIFF_TRY);
                            return 2;
                        };
                        if c == b'x' {
                            if opts.nexcludes < MAX_EXCLUDES {
                                opts.excludes[opts.nexcludes] = val;
                                opts.nexcludes += 1;
                            }
                        } else if c == b'S' {
                            opts.starting = Some(val);
                        } else {
                            let mut pathbuf = [0u8; PATH_MAX];
                            let plen = val.len().min(PATH_MAX - 1);
                            let mut q = 0usize;
                            while q < plen {
                                pathbuf[q] = val[q];
                                q += 1;
                            }
                            if !load_patterns(&pathbuf[..plen], shell, &mut opts, out) {
                                return 2;
                            }
                        }
                        k = a.len();
                    }
                    _ => {
                        puts(out, "diff: invalid option -- '");
                        out.write(&[c]);
                        puts(out, "'\n");
                        puts(out, "diff: ");
                        putb(out, DIFF_TRY);
                        return 2;
                    }
                }
            }
            i += 1;
            if used_next {
                add_disp(&mut opts, cmd.argv[i]);
                i += 1;
            }
            continue;
        }
        if nops < 4 {
            operands[nops] = i;
            nops += 1;
        } else {
            nops += 1;
        }
        i += 1;
    }
    if nops < 2 {
        let prev: &[u8] = if nops == 1 {
            cmd.argv[operands[0]]
        } else if cmd.argc > 0 {
            cmd.argv[cmd.argc - 1]
        } else {
            b"diff"
        };
        puts(out, "diff: missing operand after '");
        putb(out, prev);
        puts(out, "'\n");
        puts(out, "diff: ");
        putb(out, DIFF_TRY);
        return 2;
    }
    if nops > 2 {
        let ex = if nops <= 4 { cmd.argv[operands[2]] } else { b"" };
        puts(out, "diff: extra operand '");
        putb(out, ex);
        puts(out, "'\n");
        puts(out, "diff: ");
        putb(out, DIFF_TRY);
        return 2;
    }
    let name1 = cmd.argv[operands[0]];
    let name2 = cmd.argv[operands[1]];
    if name1 == b"-" && name2 == b"-" {
        /* Both streams are the same standard input; GNU reports identical. */
        if opts.report_same {
            puts(out, "Files - and - are identical\n");
        }
        return 0;
    }
    /* Determine types of the two operands. */
    let mut abs = [0u8; PATH_MAX];
    let n1abs = shell.abs_path(name1, &mut abs);
    let st1 = if n1abs > 0 && name1 != b"-" { fs::stat(to_str(&abs[..n1abs])) } else { None };
    let n2abs = shell.abs_path(name2, &mut abs);
    let st2 = if n2abs > 0 && name2 != b"-" { fs::stat(to_str(&abs[..n2abs])) } else { None };
    let dir1 = st1.map(|s| s.mode == fs::MODE_DIR).unwrap_or(false);
    let dir2 = st2.map(|s| s.mode == fs::MODE_DIR).unwrap_or(false);
    if dir1 || dir2 {
        if name1 == b"-" || name2 == b"-" {
            if name1 == b"-" {
                diag(out, name2, "Is a directory");
            } else {
                diag(out, name1, "Is a directory");
            }
            puts(out, "diff: Try 'diff --help' for more information.\n");
            return 2;
        }
        if dir1 && dir2 {
            return compare_dirs(shell, name1, name2, 0, &opts, stdin, out);
        }
        /* One operand is a directory and the other is a file: GNU compares
         * the file with the same basename inside that directory. */
        let (dpath, fpath): (&[u8], &[u8]) = if dir1 { (name1, name2) } else { (name2, name1) };
        let mut bi = fpath.len();
        while bi > 0 && fpath[bi - 1] != b'/' {
            bi -= 1;
        }
        let base = &fpath[bi..];
        if base.is_empty() {
            puts(out, "diff: ");
            putb(out, dpath);
            puts(out, ": Is a directory\n");
            return 2;
        }
        let mut joined = [0u8; PATH_MAX];
        let jn = join_path(&mut joined, dpath, base);
        if jn == 0 {
            puts(out, "diff: path too long\n");
            return 2;
        }
        if dir1 {
            return compare_pair(
                shell, &joined[..jn], name2, &opts, stdin, out, false, false, false,
            );
        } else {
            return compare_pair(
                shell, name1, &joined[..jn], &opts, stdin, out, false, false, false,
            );
        }
    }
    compare_pair(shell, name1, name2, &opts, stdin, out, false, false, false)
}
/* ---- sdiff entry ------------------------------------------------------ */

const SDIFF_TRY: &[u8] = b"Try 'sdiff --help' for more information.\n";
const SDIFF_MAX_NUM: usize = 1_000_000;

const SL_DIFF_PROGRAM: u8 = 1;
const SL_EXPAND_TABS: u8 = 2;
const SL_HELP: u8 = 3;
const SL_IGNORE_ALL_SPACE: u8 = 4;
const SL_IGNORE_BLANK_LINES: u8 = 5;
const SL_IGNORE_CASE: u8 = 6;
const SL_IGNORE_MATCHING_LINES: u8 = 7;
const SL_IGNORE_SPACE_CHANGE: u8 = 8;
const SL_IGNORE_TAB_EXPANSION: u8 = 9;
const SL_IGNORE_TRAILING_SPACE: u8 = 10;
const SL_LEFT_COLUMN: u8 = 11;
const SL_MINIMAL: u8 = 12;
const SL_OUTPUT: u8 = 13;
const SL_SPEED_LARGE_FILES: u8 = 14;
const SL_STRIP_TRAILING_CR: u8 = 15;
const SL_SUPPRESS_COMMON_LINES: u8 = 16;
const SL_TABSIZE: u8 = 17;
const SL_TEXT: u8 = 18;
const SL_VERSION: u8 = 19;
const SL_WIDTH: u8 = 20;

struct SLongOpt {
    name: &'static [u8],
    arg: bool,
    id: u8,
}

/* Same declaration order as GNU getopt_long's sdiff table so ambiguous
 * abbreviation diagnostics list possibilities in the same order. */
const SDIFF_LONGS: &[SLongOpt] = &[
    SLongOpt { name: b"diff-program", arg: true, id: SL_DIFF_PROGRAM },
    SLongOpt { name: b"expand-tabs", arg: false, id: SL_EXPAND_TABS },
    SLongOpt { name: b"help", arg: false, id: SL_HELP },
    SLongOpt { name: b"ignore-all-space", arg: false, id: SL_IGNORE_ALL_SPACE },
    SLongOpt { name: b"ignore-blank-lines", arg: false, id: SL_IGNORE_BLANK_LINES },
    SLongOpt { name: b"ignore-case", arg: false, id: SL_IGNORE_CASE },
    SLongOpt { name: b"ignore-matching-lines", arg: true, id: SL_IGNORE_MATCHING_LINES },
    SLongOpt { name: b"ignore-space-change", arg: false, id: SL_IGNORE_SPACE_CHANGE },
    SLongOpt { name: b"ignore-tab-expansion", arg: false, id: SL_IGNORE_TAB_EXPANSION },
    SLongOpt { name: b"ignore-trailing-space", arg: false, id: SL_IGNORE_TRAILING_SPACE },
    SLongOpt { name: b"left-column", arg: false, id: SL_LEFT_COLUMN },
    SLongOpt { name: b"minimal", arg: false, id: SL_MINIMAL },
    SLongOpt { name: b"output", arg: true, id: SL_OUTPUT },
    SLongOpt { name: b"speed-large-files", arg: false, id: SL_SPEED_LARGE_FILES },
    SLongOpt { name: b"strip-trailing-cr", arg: false, id: SL_STRIP_TRAILING_CR },
    SLongOpt { name: b"suppress-common-lines", arg: false, id: SL_SUPPRESS_COMMON_LINES },
    SLongOpt { name: b"tabsize", arg: true, id: SL_TABSIZE },
    SLongOpt { name: b"text", arg: false, id: SL_TEXT },
    SLongOpt { name: b"version", arg: false, id: SL_VERSION },
    SLongOpt { name: b"width", arg: true, id: SL_WIDTH },
];

fn sdiff_try_err(out: &mut dyn Sink) {
    puts(out, "sdiff: ");
    putb(out, SDIFF_TRY);
}

fn sdiff_add_disp<'a>(disp: &mut [&'a [u8]; MAX_DISP], ndisp: &mut usize, tok: &'a [u8]) {
    if *ndisp < MAX_DISP {
        disp[*ndisp] = tok;
        *ndisp += 1;
    }
}

fn sdiff_num(s: &[u8]) -> Option<usize> {
    let mut t = s;
    if !t.is_empty() && t[0] == b'+' {
        t = &t[1..];
    }
    parse_num(t)
}

fn sdiff_invalid_num(out: &mut dyn Sink, what: &[u8], val: &[u8]) {
    puts(out, "diff: invalid ");
    putb(out, what);
    puts(out, " '");
    putb(out, val);
    puts(out, "'\n");
    puts(out, "diff: ");
    putb(out, DIFF_TRY);
}

pub(super) fn cmd_sdiff<'a>(
    shell: &mut Shell,
    cmd: &Cmd<'a>,
    stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    let mut cmp = CmpOpts {
        icase: false,
        tab_exp: false,
        trail_space: false,
        space_change: false,
        all_space: false,
        blank_lines: false,
        text: false,
        strip_cr: false,
        minimal: false,
        ed_nl: false,
    };
    let mut expand_tabs = false;
    let mut left_column = false;
    let mut suppress_common = false;
    let mut width_tok: Option<&'a [u8]> = None;
    let mut tabsize_tok: Option<&'a [u8]> = None;
    let mut output_tok: Option<&'a [u8]> = None;
    let mut diff_prog: Option<&'a [u8]> = None;
    let mut unsupported_i = false;
    let mut disp: [&'a [u8]; MAX_DISP] = [b""; MAX_DISP];
    let mut ndisp = 0usize;
    let mut operands = [0usize; 4];
    let mut nops = 0usize;
    let mut only_operands = false;
    let mut i = 1usize;
    while i < cmd.argc {
        let a = cmd.argv[i];
        if !only_operands && a == b"--" {
            only_operands = true;
            i += 1;
            continue;
        }
        if !only_operands && a.len() >= 2 && a[0] == b'-' && a[1] == b'-' {
            let body = &a[2..];
            let eq = body.iter().position(|&x| x == b'=');
            let name = match eq {
                Some(p) => &body[..p],
                None => body,
            };
            let mut matches = [0usize; 20];
            let mut nm = 0usize;
            let mut exact: Option<usize> = None;
            let mut mi = 0usize;
            while mi < SDIFF_LONGS.len() {
                let nmb = SDIFF_LONGS[mi].name;
                if nmb == name {
                    exact = Some(mi);
                    break;
                }
                if nmb.starts_with(name) && nm < matches.len() {
                    matches[nm] = mi;
                    nm += 1;
                }
                mi += 1;
            }
            let idx = if let Some(x) = exact {
                x
            } else if nm == 1 {
                matches[0]
            } else if nm > 1 {
                puts(out, "sdiff: option '");
                putb(out, a);
                puts(out, "' is ambiguous; possibilities:");
                let mut q = 0usize;
                while q < nm {
                    puts(out, " '--");
                    putb(out, SDIFF_LONGS[matches[q]].name);
                    puts(out, "'");
                    q += 1;
                }
                out.write(b"\n");
                sdiff_try_err(out);
                return 2;
            } else {
                puts(out, "sdiff: unrecognized option '");
                putb(out, a);
                puts(out, "'\n");
                sdiff_try_err(out);
                return 2;
            };
            let opt = &SDIFF_LONGS[idx];
            let eqval: Option<&'a [u8]> = match eq {
                Some(p) => Some(&body[p + 1..]),
                None => None,
            };
            let val: Option<&'a [u8]> = if opt.arg {
                match eqval {
                    Some(v) => Some(v),
                    None => {
                        if i + 1 < cmd.argc {
                            i += 1;
                            Some(cmd.argv[i])
                        } else {
                            puts(out, "sdiff: option '--");
                            putb(out, opt.name);
                            puts(out, "' requires an argument\n");
                            sdiff_try_err(out);
                            return 2;
                        }
                    }
                }
            } else {
                if eqval.is_some() {
                    puts(out, "sdiff: option '--");
                    putb(out, opt.name);
                    puts(out, "' doesn't allow an argument\n");
                    sdiff_try_err(out);
                    return 2;
                }
                None
            };
            match opt.id {
                SL_HELP => {
                    putb(out, SDIFF_HELP);
                    return 0;
                }
                SL_VERSION => {
                    puts(out, "sdiff (Novus OS nsh) 1.0\n");
                    return 0;
                }
                SL_EXPAND_TABS => {
                    expand_tabs = true;
                    sdiff_add_disp(&mut disp, &mut ndisp, b"-t");
                }
                SL_IGNORE_ALL_SPACE => {
                    cmp.all_space = true;
                    sdiff_add_disp(&mut disp, &mut ndisp, b"-w");
                }
                SL_IGNORE_BLANK_LINES => {
                    cmp.blank_lines = true;
                    sdiff_add_disp(&mut disp, &mut ndisp, b"-B");
                }
                SL_IGNORE_CASE => {
                    cmp.icase = true;
                    sdiff_add_disp(&mut disp, &mut ndisp, b"-i");
                }
                SL_IGNORE_MATCHING_LINES => {
                    unsupported_i = true;
                    if let Some(v) = val {
                        sdiff_add_disp(&mut disp, &mut ndisp, b"-I");
                        sdiff_add_disp(&mut disp, &mut ndisp, v);
                    }
                }
                SL_IGNORE_SPACE_CHANGE => {
                    cmp.space_change = true;
                    sdiff_add_disp(&mut disp, &mut ndisp, b"-b");
                }
                SL_IGNORE_TAB_EXPANSION => {
                    cmp.tab_exp = true;
                    sdiff_add_disp(&mut disp, &mut ndisp, b"-E");
                }
                SL_IGNORE_TRAILING_SPACE => {
                    cmp.trail_space = true;
                    sdiff_add_disp(&mut disp, &mut ndisp, b"-Z");
                }
                SL_LEFT_COLUMN => {
                    left_column = true;
                    sdiff_add_disp(&mut disp, &mut ndisp, b"--left-column");
                }
                SL_MINIMAL => {
                    cmp.minimal = true;
                    sdiff_add_disp(&mut disp, &mut ndisp, b"-d");
                }
                SL_OUTPUT => {
                    output_tok = val;
                }
                SL_SPEED_LARGE_FILES => {
                    sdiff_add_disp(&mut disp, &mut ndisp, b"-H");
                }
                SL_STRIP_TRAILING_CR => {
                    cmp.strip_cr = true;
                    sdiff_add_disp(&mut disp, &mut ndisp, b"--strip-trailing-cr");
                }
                SL_SUPPRESS_COMMON_LINES => {
                    suppress_common = true;
                    sdiff_add_disp(&mut disp, &mut ndisp, b"--suppress-common-lines");
                }
                SL_TABSIZE => {
                    tabsize_tok = val;
                    sdiff_add_disp(&mut disp, &mut ndisp, b"--tabsize");
                    if let Some(v) = val {
                        sdiff_add_disp(&mut disp, &mut ndisp, v);
                    }
                }
                SL_TEXT => {
                    cmp.text = true;
                    sdiff_add_disp(&mut disp, &mut ndisp, b"-a");
                }
                SL_WIDTH => {
                    width_tok = val;
                    sdiff_add_disp(&mut disp, &mut ndisp, b"-W");
                    if let Some(v) = val {
                        sdiff_add_disp(&mut disp, &mut ndisp, v);
                    }
                }
                SL_DIFF_PROGRAM => {
                    diff_prog = val;
                }
                _ => {}
            }
            i += 1;
            continue;
        }
        if !only_operands && a.len() >= 2 && a[0] == b'-' {
            let mut k = 1usize;
            while k < a.len() {
                let c = a[k];
                if c == b'w' || c == b'o' || c == b'I' {
                    let val: &'a [u8] = if k + 1 < a.len() {
                        &a[k + 1..]
                    } else if i + 1 < cmd.argc {
                        i += 1;
                        cmd.argv[i]
                    } else {
                        puts(out, "sdiff: option requires an argument -- '");
                        out.write(&[c]);
                        puts(out, "'\n");
                        sdiff_try_err(out);
                        return 2;
                    };
                    if c == b'w' {
                        width_tok = Some(val);
                        sdiff_add_disp(&mut disp, &mut ndisp, b"-W");
                        sdiff_add_disp(&mut disp, &mut ndisp, val);
                    } else if c == b'o' {
                        output_tok = Some(val);
                    } else {
                        unsupported_i = true;
                        sdiff_add_disp(&mut disp, &mut ndisp, b"-I");
                        sdiff_add_disp(&mut disp, &mut ndisp, val);
                    }
                    k = a.len();
                    continue;
                }
                match c {
                    b'a' => {
                        cmp.text = true;
                        sdiff_add_disp(&mut disp, &mut ndisp, b"-a");
                    }
                    b'b' => {
                        cmp.space_change = true;
                        sdiff_add_disp(&mut disp, &mut ndisp, b"-b");
                    }
                    b'B' => {
                        cmp.blank_lines = true;
                        sdiff_add_disp(&mut disp, &mut ndisp, b"-B");
                    }
                    b'd' => {
                        cmp.minimal = true;
                        sdiff_add_disp(&mut disp, &mut ndisp, b"-d");
                    }
                    b'E' => {
                        cmp.tab_exp = true;
                        sdiff_add_disp(&mut disp, &mut ndisp, b"-E");
                    }
                    b'H' => {
                        sdiff_add_disp(&mut disp, &mut ndisp, b"-H");
                    }
                    b'i' => {
                        cmp.icase = true;
                        sdiff_add_disp(&mut disp, &mut ndisp, b"-i");
                    }
                    b'l' => {
                        left_column = true;
                        sdiff_add_disp(&mut disp, &mut ndisp, b"--left-column");
                    }
                    b's' => {
                        suppress_common = true;
                        sdiff_add_disp(&mut disp, &mut ndisp, b"--suppress-common-lines");
                    }
                    b't' => {
                        expand_tabs = true;
                        sdiff_add_disp(&mut disp, &mut ndisp, b"-t");
                    }
                    b'v' => {
                        puts(out, "sdiff (Novus OS nsh) 1.0\n");
                        return 0;
                    }
                    b'W' => {
                        cmp.all_space = true;
                        sdiff_add_disp(&mut disp, &mut ndisp, b"-w");
                    }
                    b'Z' => {
                        cmp.trail_space = true;
                        sdiff_add_disp(&mut disp, &mut ndisp, b"-Z");
                    }
                    _ => {
                        puts(out, "sdiff: invalid option -- '");
                        out.write(&[c]);
                        puts(out, "'\n");
                        sdiff_try_err(out);
                        return 2;
                    }
                }
                k += 1;
            }
            i += 1;
            continue;
        }
        if nops < 4 {
            operands[nops] = i;
        }
        nops += 1;
        i += 1;
    }
    if nops < 2 {
        let prev: &[u8] = if nops == 1 {
            cmd.argv[operands[0]]
        } else if cmd.argc > 0 {
            cmd.argv[cmd.argc - 1]
        } else {
            b"sdiff"
        };
        puts(out, "sdiff: missing operand after '");
        putb(out, prev);
        puts(out, "'\n");
        sdiff_try_err(out);
        return 2;
    }
    if nops > 2 {
        puts(out, "sdiff: extra operand '");
        putb(out, cmd.argv[operands[2]]);
        puts(out, "'\n");
        sdiff_try_err(out);
        return 2;
    }
    if output_tok.is_some() {
        puts(out, "sdiff: interactive merge (-o) is not supported by nsh sdiff\n");
        return 2;
    }
    if unsupported_i {
        puts(out, "sdiff: option '-I' is not supported by nsh sdiff\n");
        return 2;
    }
    if let Some(p) = diff_prog {
        let base = match p.iter().rposition(|&x| x == b'/') {
            Some(pos) => &p[pos + 1..],
            None => p,
        };
        if base != b"diff" {
            puts(out, "sdiff: subsidiary program '");
            putb(out, p);
            puts(out, "' is not supported by nsh sdiff\n");
            return 2;
        }
    }
    let mut width = 0usize;
    if let Some(v) = width_tok {
        match sdiff_num(v) {
            Some(n) if n > 0 && n <= SDIFF_MAX_NUM => width = n,
            _ => {
                sdiff_invalid_num(out, b"width", v);
                return 2;
            }
        }
    }
    let mut tabsize = 0usize;
    if let Some(v) = tabsize_tok {
        match sdiff_num(v) {
            Some(n) if n > 0 && n <= SDIFF_MAX_NUM => tabsize = n,
            _ => {
                sdiff_invalid_num(out, b"tabsize", v);
                return 2;
            }
        }
    }
    sdiff_add_disp(&mut disp, &mut ndisp, b"-y");
    sdiff_add_disp(&mut disp, &mut ndisp, b"--");
    let opts = Opts {
        mode: Mode::SideBySide,
        context: 3,
        brief: false,
        report_same: false,
        labels: [None, None],
        nlabels: 0,
        recursive: false,
        new_file: false,
        unidir_new: false,
        excludes: [b""; MAX_EXCLUDES],
        nexcludes: 0,
        starting: None,
        cmp,
        width,
        tabsize,
        expand_tabs,
        left_column,
        suppress_common,
        disp,
        ndisp,
    };
    let name1 = cmd.argv[operands[0]];
    let name2 = cmd.argv[operands[1]];
    let mut abs = [0u8; PATH_MAX];
    let n1abs = shell.abs_path(name1, &mut abs);
    let st1 = if n1abs > 0 && name1 != b"-" { fs::stat(to_str(&abs[..n1abs])) } else { None };
    let n2abs = shell.abs_path(name2, &mut abs);
    let st2 = if n2abs > 0 && name2 != b"-" { fs::stat(to_str(&abs[..n2abs])) } else { None };
    let dir1 = st1.map(|s| s.mode == fs::MODE_DIR).unwrap_or(false);
    let dir2 = st2.map(|s| s.mode == fs::MODE_DIR).unwrap_or(false);
    if dir1 || dir2 {
        if name1 == b"-" || name2 == b"-" {
            if name1 == b"-" {
                diag(out, name2, "Is a directory");
            } else {
                diag(out, name1, "Is a directory");
            }
            puts(out, "sdiff: Try 'sdiff --help' for more information.\n");
            return 2;
        }
        if dir1 && dir2 {
            return compare_dirs(shell, name1, name2, 0, &opts, stdin, out);
        }
        let (dpath, fpath): (&[u8], &[u8]) = if dir1 { (name1, name2) } else { (name2, name1) };
        let mut bi = fpath.len();
        while bi > 0 && fpath[bi - 1] != b'/' {
            bi -= 1;
        }
        let base = &fpath[bi..];
        if base.is_empty() {
            puts(out, "diff: ");
            putb(out, dpath);
            puts(out, ": Is a directory\n");
            return 2;
        }
        let mut joined = [0u8; PATH_MAX];
        let jn = join_path(&mut joined, dpath, base);
        if jn == 0 {
            puts(out, "diff: path too long\n");
            return 2;
        }
        if dir1 {
            return compare_pair(
                shell, &joined[..jn], name2, &opts, stdin, out, false, false, false,
            );
        } else {
            return compare_pair(
                shell, name1, &joined[..jn], &opts, stdin, out, false, false, false,
            );
        }
    }
    compare_pair(shell, name1, name2, &opts, stdin, out, false, false, false)
}
