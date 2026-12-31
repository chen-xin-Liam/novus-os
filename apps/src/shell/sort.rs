//! `sort`: sort text lines.
//!
//! nsh had no `sort` builtin, so `sort file`, `sort -n`, `sort -k2 file` and
//! `... | sort | uniq` all failed with "sort: command not found". Input is
//! loaded into a fixed static arena and sorted in place with heapsort, so no
//! heap is needed. Supported GNU-compatible features: `-r`, `-n`, `-g`, `-h`,
//! `-M`, `-V`, `-R`, `-u`, `-f`, `-b`, `-d`, `-i`, `-s`, `-z`, `-c`, `-C`,
//! `-m`, `-t SEP`, `-k F[.C][opts][,F[.C][opts]]` (multiple keys), `-o FILE`
//! (including sorting a file onto itself), `--files0-from=F` (NUL-separated
//! input file names read from F or stdin), `--random-source=FILE` and the
//! matching long options.
//! Numeric keys compare arbitrary-length decimal values exactly; `-g` parses
//! decimal/exponential/hexadecimal floats, infinities and NaN like GNU general
//! numeric sort; `-h` orders by unit magnitude (K/k M G T P E Z Y) then numeric
//! value like GNU human-numeric sort; `-M` compares month names like GNU
//! month sort; `-V` uses GNU filevercmp version ordering. Capacity is bounded
//! (256 KiB of line data and 8192 lines); exceeding it is diagnosed rather
//! than truncating.

use super::{to_str, Cmd, Sink, Shell, Stdin, MAX_ARGS, PATH_MAX};
use super::md5sum::Md5;
use crate::fs;
use core::cell::UnsafeCell;

const SORT_HELP: &[u8] = br#"Usage: sort [OPTION]... [FILE]...
  or:  sort [OPTION]... --files0-from=F
Write sorted concatenation of all FILE(s) to standard output.

With no FILE, or when FILE is -, read standard input.

Mandatory arguments to long options are mandatory for short options too.
Ordering options:

  -b, --ignore-leading-blanks  ignore leading blanks
  -d, --dictionary-order      consider only blanks and alphanumeric characters
  -f, --ignore-case           fold lower case to upper case characters
  -g, --general-numeric-sort  compare according to general numerical value
  -i, --ignore-nonprinting    consider only printable characters
  -M, --month-sort            compare (unknown) < 'JAN' < ... < 'DEC'
  -h, --human-numeric-sort    compare human readable numbers (e.g., 2K 1G)
  -n, --numeric-sort          compare according to string numerical value
  -R, --random-sort           shuffle, but group identical keys.  See shuf(1)
      --random-source=FILE    get random bytes from FILE
  -r, --reverse               reverse the result of comparisons
      --sort=WORD             sort according to WORD:
                                general-numeric -g, human-numeric -h, month -M,
                                numeric -n, random -R, version -V
  -V, --version-sort          natural sort of (version) numbers within text

Other options:

      --batch-size=NMERGE   merge at most NMERGE inputs at once;
                            for more use temp files
  -c, --check, --check=diagnose-first  check for sorted input; do not sort
  -C, --check=quiet, --check=silent  like -c, but do not report first bad line
      --compress-program=PROG  compress temporaries with PROG;
                              decompress them with PROG -d
      --debug               annotate the part of the line used to sort,
                              and warn about questionable usage to stderr
      --files0-from=F       read input from the files specified by
                            NUL-terminated names in file F;
                            If F is - then read names from standard input
  -k, --key=KEYDEF          sort via a key; KEYDEF gives location and type
  -m, --merge               merge already sorted files; do not sort
  -o, --output=FILE         write result to FILE instead of standard output
  -s, --stable              stabilize sort by disabling last-resort comparison
  -S, --buffer-size=SIZE    use SIZE for main memory buffer
  -t, --field-separator=SEP  use SEP instead of non-blank to blank transition
  -T, --temporary-directory=DIR  use DIR for temporaries, not $TMPDIR or /tmp;
                              multiple options specify multiple directories
      --parallel=N          change the number of sorts run concurrently to N
  -u, --unique              with -c, check for strict ordering;
                              without -c, output only the first of an equal run
  -z, --zero-terminated     line delimiter is NUL, not newline
      --help     display this help and exit
      --version  output version information and exit

KEYDEF is F[.C][OPTS][,F[.C][OPTS]] for start and stop position, where F is a
field number and C a character position in the field; both are origin 1, and
the stop position defaults to the line's end.  If neither -t nor -b is in
effect, characters in a field are counted from the beginning of the preceding
whitespace.  OPTS is one or more single-letter ordering options [bdfgiMhnRrV],
which override global ordering options for that key.  If no key is given, use
the entire line as the key.  Use --debug to diagnose incorrect key usage.

SIZE may be followed by the following multiplicative suffixes:
% 1% of memory, b 1, K 1024 (default), and so on for M, G, T, P, E, Z, Y.

*** WARNING ***
The locale specified by the environment affects sort order.
Set LC_ALL=C to get the traditional sort order that uses
native byte values.

GNU coreutils online help: <https://www.gnu.org/software/coreutils/>
Report any translation bugs to <https://translationproject.org/team/>
Full documentation <https://www.gnu.org/software/coreutils/sort>
or available locally via: info '(coreutils) sort invocation'
"#;
const TRY_HELP: &[u8] = b"Try 'sort --help' for more information.\n";

const DATA_MAX: usize = 256 * 1024;
const MAX_LINES: usize = 8192;
const MAX_KEYS: usize = 8;

#[derive(Clone, Copy)]
struct LineRec {
    off: u32,
    len: u32,
    src: u16,
    ln: u32,
}

struct Store {
    data: UnsafeCell<[u8; DATA_MAX]>,
    lines: UnsafeCell<[LineRec; MAX_LINES]>,
    order: UnsafeCell<[u16; MAX_LINES]>,
    mheads: UnsafeCell<[u16; MAX_LINES]>,
}

unsafe impl Sync for Store {}

struct LabelStore {
    data: UnsafeCell<[u8; 64 * 1024]>,
    spans: UnsafeCell<[(u32, u32); MAX_LINES]>,
}

unsafe impl Sync for LabelStore {}

static LABELS: LabelStore = LabelStore {
    data: UnsafeCell::new([0u8; 64 * 1024]),
    spans: UnsafeCell::new([(0, 0); MAX_LINES]),
};

fn store_label(arena: &mut usize, src: usize, bytes: &[u8]) -> bool {
    if src >= MAX_LINES || *arena + bytes.len() > 64 * 1024 {
        return false;
    }
    unsafe {
        let dst = (LABELS.data.get() as *mut u8).add(*arena);
        for (k, b) in bytes.iter().enumerate() {
            *dst.add(k) = *b;
        }
        *((LABELS.spans.get() as *mut (u32, u32)).add(src)) =
            (*arena as u32, bytes.len() as u32);
    }
    *arena += bytes.len();
    true
}

fn label_bytes(src: usize) -> &'static [u8] {
    unsafe {
        let sp = *((LABELS.spans.get() as *const (u32, u32)).add(src));
        core::slice::from_raw_parts(
            (LABELS.data.get() as *const u8).add(sp.0 as usize),
            sp.1 as usize,
        )
    }
}

static STORE: Store = Store {
    data: UnsafeCell::new([0u8; DATA_MAX]),
    lines: UnsafeCell::new([LineRec { off: 0, len: 0, src: 0, ln: 0 }; MAX_LINES]),
    order: UnsafeCell::new([0u16; MAX_LINES]),
    mheads: UnsafeCell::new([0u16; MAX_LINES]),
};

fn line_rec(i: usize) -> LineRec {
    unsafe { *((STORE.lines.get() as *const LineRec).add(i)) }
}

fn line_slice(i: usize) -> &'static [u8] {
    let r = line_rec(i);
    unsafe {
        core::slice::from_raw_parts(
            (STORE.data.get() as *const u8).add(r.off as usize),
            r.len as usize,
        )
    }
}

fn order_get(i: usize) -> u16 {
    unsafe { *((STORE.order.get() as *const u16).add(i)) }
}

fn order_set(i: usize, v: u16) {
    unsafe {
        *((STORE.order.get() as *mut u16).add(i)) = v;
    }
}

fn puts(out: &mut dyn Sink, s: &str) {
    out.write(s.as_bytes());
}

fn putb(out: &mut dyn Sink, b: &[u8]) {
    out.write(b);
}

fn try_help(out: &mut dyn Sink) {
    putb(out, TRY_HELP);
}

fn is_blank(b: u8) -> bool {
    b == b' ' || b == b'\t'
}

fn write_uint(out: &mut dyn Sink, mut v: u32) {
    let mut digits = [0u8; 16];
    let mut at = digits.len();
    if v == 0 {
        at -= 1;
        digits[at] = b'0';
    } else {
        while v > 0 {
            at -= 1;
            digits[at] = b'0' + (v % 10) as u8;
            v /= 10;
        }
    }
    out.write(&digits[at..]);
}

/* ---- line loading ------------------------------------------------------ */

struct Loader {
    dlen: usize,
    cur_start: usize,
    cur_len: usize,
    n: usize,
    overflow: bool,
}

impl Loader {
    fn new() -> Loader {
        Loader {
            dlen: 0,
            cur_start: 0,
            cur_len: 0,
            n: 0,
            overflow: false,
        }
    }

    fn begin_source(&mut self) {
        self.cur_start = self.dlen;
        self.cur_len = 0;
    }

    fn finish_line(&mut self, src: u16, ln: u32) {
        if self.n >= MAX_LINES {
            self.overflow = true;
        } else {
            let rec = LineRec {
                off: self.cur_start as u32,
                len: self.cur_len as u32,
                src,
                ln,
            };
            unsafe {
                *((STORE.lines.get() as *mut LineRec).add(self.n)) = rec;
            }
            self.n += 1;
        }
        self.cur_start = self.dlen;
        self.cur_len = 0;
    }

    fn feed(&mut self, chunk: &[u8], delim: u8, src: u16, lineno: &mut u32) {
        let mut i = 0usize;
        while i < chunk.len() {
            let b = chunk[i];
            i += 1;
            if b == delim {
                self.finish_line(src, *lineno);
                *lineno = lineno.saturating_add(1);
            } else if !self.overflow {
                if self.dlen >= DATA_MAX {
                    self.overflow = true;
                } else {
                    unsafe {
                        *((STORE.data.get() as *mut u8).add(self.dlen)) = b;
                    }
                    self.dlen += 1;
                    self.cur_len += 1;
                }
            }
        }
    }

    fn end_source(&mut self, src: u16, lineno: u32) {
        if self.cur_len > 0 && !self.overflow {
            self.finish_line(src, lineno);
        } else {
            self.cur_start = self.dlen;
            self.cur_len = 0;
        }
    }
}

fn load_stdin(
    loader: &mut Loader,
    stdin: &mut Stdin,
    delim: u8,
    src: u16,
) {
    loader.begin_source();
    let mut lineno: u32 = 1;
    let mut buf = [0u8; fs::IO_MAX];
    loop {
        let n = stdin.read(&mut buf);
        if n == 0 {
            break;
        }
        loader.feed(&buf[..n], delim, src, &mut lineno);
        if loader.overflow {
            break;
        }
    }
    loader.end_source(src, lineno);
}

fn load_file(
    shell: &mut Shell,
    arg: &[u8],
    loader: &mut Loader,
    delim: u8,
    src: u16,
    out: &mut dyn Sink,
) -> bool {
    if arg.is_empty() {
        puts(out, "sort: cannot read: '': No such file or directory\n");
        return false;
    }
    let mut abs = [0u8; PATH_MAX];
    let n = shell.abs_path(arg, &mut abs);
    if n == 0 {
        puts(out, "sort: cannot read: ");
        putb(out, arg);
        puts(out, ": Invalid argument\n");
        return false;
    }
    let ap = to_str(&abs[..n]);
    match fs::stat(ap) {
        None => {
            puts(out, "sort: cannot read: ");
            putb(out, arg);
            puts(out, ": No such file or directory\n");
            return false;
        }
        Some(st) if st.mode == fs::MODE_DIR => {
            puts(out, "sort: read failed: ");
            putb(out, arg);
            puts(out, ": Is a directory\n");
            return false;
        }
        Some(_) => {}
    }
    let fd = match fs::open(ap, false) {
        Some(f) => f,
        None => {
            puts(out, "sort: cannot read: ");
            putb(out, arg);
            puts(out, ": Permission denied\n");
            return false;
        }
    };
    loader.begin_source();
    let mut lineno: u32 = 1;
    let mut buf = [0u8; fs::IO_MAX];
    let mut ok = true;
    loop {
        let r = fs::read(fd, &mut buf);
        if r < 0 {
            puts(out, "sort: read failed: ");
            putb(out, arg);
            puts(out, ": Input/output error\n");
            ok = false;
            break;
        }
        if r == 0 {
            break;
        }
        loader.feed(&buf[..r as usize], delim, src, &mut lineno);
        if loader.overflow {
            break;
        }
    }
    fs::close(fd);
    if ok {
        loader.end_source(src, lineno);
    }
    ok
}

/* ---- options and key specifications ------------------------------------ */

#[derive(Clone, Copy)]
struct Flags {
    numeric: bool,
    general: bool,
    human: bool,
    month: bool,
    random: bool,
    version_sort: bool,
    fold: bool,
    blanks: bool,
    dict: bool,
    nonprint: bool,
    reverse: bool,
}

impl Flags {
    fn empty() -> Flags {
        Flags {
            numeric: false,
            general: false,
            human: false,
            month: false,
            random: false,
            version_sort: false,
            fold: false,
            blanks: false,
            dict: false,
            nonprint: false,
            reverse: false,
        }
    }
}

#[derive(Clone, Copy)]
struct KeySpec {
    whole: bool,
    sf: u32,
    sc: u32,
    ef: u32, /* 0 means no end field */
    ec: u32, /* 0 means no end character */
    local: Flags,
    has_local: bool,
    b_start: bool,
    b_end: bool,
    legacy: bool, /* created from obsolete +N syntax */
}

impl KeySpec {
    fn default_key() -> KeySpec {
        KeySpec {
            whole: true,
            sf: 1,
            sc: 1,
            ef: 0,
            ec: 0,
            local: Flags::empty(),
            has_local: false,
            b_start: false,
            b_end: false,
            legacy: false,
        }
    }
}

struct Plan<'a> {
    global: Flags,
    keys: [KeySpec; MAX_KEYS],
    nkeys: usize,
    sep: Option<u8>,
    unique: bool,
    stable: bool,
    check: bool,
    silent_check: bool,
    merge: bool,
    zero: bool,
    output: Option<&'a [u8]>,
    files0: Option<&'a [u8]>,
    random_source: Option<&'a [u8]>,
    random_seed: [u8; 16],
    ops: [usize; MAX_ARGS],
    nops: usize,
    debug: bool,
    compress: Option<&'a [u8]>,
    help: bool,
    version: bool,
}

impl<'a> Plan<'a> {
    fn new() -> Plan<'a> {
        Plan {
            global: Flags::empty(),
            keys: [KeySpec::default_key(); MAX_KEYS],
            nkeys: 0,
            sep: None,
            unique: false,
            stable: false,
            check: false,
            silent_check: false,
            merge: false,
            zero: false,
            output: None,
            files0: None,
            random_source: None,
            random_seed: [0u8; 16],
            ops: [0; MAX_ARGS],
            nops: 0,
            debug: false,
            compress: None,
            help: false,
            version: false,
        }
    }

    fn effective(&self, k: &KeySpec) -> Flags {
        if k.has_local {
            k.local
        } else {
            self.global
        }
    }
}

fn parse_decimal_u32(s: &[u8], i: &mut usize) -> Option<u32> {
    let start = *i;
    let mut v: u64 = 0;
    while *i < s.len() && s[*i].is_ascii_digit() {
        v = v * 10 + (s[*i] - b'0') as u64;
        *i += 1;
        if v > 1_000_000 {
            return None;
        }
    }
    if *i == start {
        return None;
    }
    Some(v as u32)
}

fn key_err_spec(out: &mut dyn Sink, kind: &str, spec: &[u8]) {
    puts(out, "sort: ");
    puts(out, kind);
    puts(out, ": invalid field specification '");
    putb(out, spec);
    puts(out, "'\n");
}

fn parse_key_letters(s: &[u8], i: &mut usize, f: &mut Flags, any: &mut bool,
                     b_phase: u8, b_start: &mut bool, b_end: &mut bool) -> bool {
    while *i < s.len() {
        let b = s[*i];
        match b {
            b'b' => {
                f.blanks = true;
                if b_phase == 0 { *b_start = true; } else { *b_end = true; }
            }
            b'f' => f.fold = true,
            b'd' => f.dict = true,
            b'i' => f.nonprint = true,
            b'n' => {
                f.numeric = true;
            }
            b'g' => {
                f.general = true;
            }
            b'h' => {
                f.human = true;
            }
            b'M' => {
                f.month = true;
            }
            b'R' => {
                f.random = true;
            }
            b'V' => {
                f.version_sort = true;
            }
            b'r' => f.reverse = true,
            b',' => return true,
            _ => return false,
        }
        *any = true;
        *i += 1;
    }
    true
}

fn parse_keydef(arg: &[u8], out: &mut dyn Sink) -> Option<KeySpec> {
    let mut i = 0usize;
    if i >= arg.len() || !arg[i].is_ascii_digit() {
        puts(out, "sort: invalid number at field start: invalid count at start of '");
        putb(out, arg);
        puts(out, "'\n");
        return None;
    }
    let sf = parse_decimal_u32(arg, &mut i)?;
    if sf == 0 {
        key_err_spec(out, "field number is zero", arg);
        return None;
    }
    let mut sc: u32 = 1;
    if i < arg.len() && arg[i] == b'.' {
        i += 1;
        let c = match parse_decimal_u32(arg, &mut i) {
            Some(v) => v,
            None => {
                key_err_spec(out, "invalid number after '.'", arg);
                return None;
            }
        };
        if c == 0 {
            key_err_spec(out, "character offset is zero", arg);
            return None;
        }
        sc = c;
    }
    let mut local = Flags::empty();
    let mut any = false;
    let mut b_start = false;
    let mut b_end = false;
    if !parse_key_letters(arg, &mut i, &mut local, &mut any, 0, &mut b_start, &mut b_end) {
        key_err_spec(out, "stray character in field spec", arg);
        return None;
    }
    let mut ef: u32 = 0;
    let mut ec: u32 = 0;
    if i < arg.len() && arg[i] == b',' {
        i += 1;
        if i >= arg.len() || !arg[i].is_ascii_digit() {
            key_err_spec(out, "invalid number after ','", arg);
            return None;
        }
        ef = parse_decimal_u32(arg, &mut i)?;
        if ef == 0 {
            key_err_spec(out, "field number is zero", arg);
            return None;
        }
        if i < arg.len() && arg[i] == b'.' {
            i += 1;
            ec = match parse_decimal_u32(arg, &mut i) {
                Some(v) => v,
                None => {
                    key_err_spec(out, "invalid number after '.'", arg);
                    return None;
                }
            };
            if ec == 0 {
                key_err_spec(out, "character offset is zero", arg);
                return None;
            }
        }
        if !parse_key_letters(arg, &mut i, &mut local, &mut any, 1, &mut b_start, &mut b_end) {
            key_err_spec(out, "stray character in field spec", arg);
            return None;
        }
    }
    if i != arg.len() {
        key_err_spec(out, "stray character in field spec", arg);
        return None;
    }
    Some(KeySpec {
        whole: false,
        sf,
        sc,
        ef,
        ec,
        local,
        has_local: any,
        b_start,
        b_end,
        legacy: false,
    })
}

fn set_sep(p: &mut Plan, arg: &[u8], out: &mut dyn Sink) -> bool {
    if arg.is_empty() {
        puts(out, "sort: empty tab\n");
        return false;
    }
    let newtab: u8;
    if arg.len() == 1 {
        newtab = arg[0];
    } else if arg == b"\\0" {
        newtab = 0;
    } else {
        puts(out, "sort: multi-character tab '");
        putb(out, arg);
        puts(out, "'\n");
        return false;
    }
    if let Some(prev) = p.sep {
        if prev != newtab {
            puts(out, "sort: incompatible tabs\n");
            return false;
        }
    } else {
        p.sep = Some(newtab);
    }
    true
}

fn bad_short(out: &mut dyn Sink, c: u8) {
    puts(out, "sort: invalid option -- '");
    out.write(&[c]);
    puts(out, "'\n");
    try_help(out);
}

fn short_needs_arg(out: &mut dyn Sink, c: u8) {
    puts(out, "sort: option requires an argument -- '");
    out.write(&[c]);
    puts(out, "'\n");
    try_help(out);
}

fn set_random_source<'a>(
    p: &mut Plan<'a>,
    val: &'a [u8],
    out: &mut dyn Sink,
) -> bool {
    if let Some(prev) = p.random_source {
        if prev != val {
            puts(out, "sort: multiple random sources specified\n");
            return false;
        }
    } else {
        p.random_source = Some(val);
    }
    true
}

/* ---- GNU-compatible option layer (coreutils 8.32) --------------------- */

const MAX_NMERGE: u64 = 20477;

#[derive(Clone, Copy, PartialEq)]
enum LongArg {
    No,
    Req,
    Opt,
}

struct LongOpt {
    name: &'static [u8],
    arg: LongArg,
    id: u16,
}

const OID_SORT: u16 = 300;
const OID_CHECK: u16 = 301;
const OID_COMPRESS: u16 = 302;
const OID_DEBUG: u16 = 303;
const OID_FILES0: u16 = 304;
const OID_RANDOM_SOURCE: u16 = 305;
const OID_BATCH: u16 = 306;
const OID_PARALLEL: u16 = 307;
const OID_HELP: u16 = 308;
const OID_VERSION: u16 = 309;

/// GNU sort 8.32 `long_options[]` in declaration order (the order is
/// visible in getopt_long ambiguity diagnostics).
const LONG_OPTS: &[LongOpt] = &[
    LongOpt { name: b"ignore-leading-blanks", arg: LongArg::No, id: b'b' as u16 },
    LongOpt { name: b"check", arg: LongArg::Opt, id: OID_CHECK },
    LongOpt { name: b"compress-program", arg: LongArg::Req, id: OID_COMPRESS },
    LongOpt { name: b"debug", arg: LongArg::No, id: OID_DEBUG },
    LongOpt { name: b"dictionary-order", arg: LongArg::No, id: b'd' as u16 },
    LongOpt { name: b"ignore-case", arg: LongArg::No, id: b'f' as u16 },
    LongOpt { name: b"files0-from", arg: LongArg::Req, id: OID_FILES0 },
    LongOpt { name: b"general-numeric-sort", arg: LongArg::No, id: b'g' as u16 },
    LongOpt { name: b"ignore-nonprinting", arg: LongArg::No, id: b'i' as u16 },
    LongOpt { name: b"key", arg: LongArg::Req, id: b'k' as u16 },
    LongOpt { name: b"merge", arg: LongArg::No, id: b'm' as u16 },
    LongOpt { name: b"month-sort", arg: LongArg::No, id: b'M' as u16 },
    LongOpt { name: b"numeric-sort", arg: LongArg::No, id: b'n' as u16 },
    LongOpt { name: b"human-numeric-sort", arg: LongArg::No, id: b'h' as u16 },
    LongOpt { name: b"version-sort", arg: LongArg::No, id: b'V' as u16 },
    LongOpt { name: b"random-sort", arg: LongArg::No, id: b'R' as u16 },
    LongOpt { name: b"random-source", arg: LongArg::Req, id: OID_RANDOM_SOURCE },
    LongOpt { name: b"sort", arg: LongArg::Req, id: OID_SORT },
    LongOpt { name: b"output", arg: LongArg::Req, id: b'o' as u16 },
    LongOpt { name: b"reverse", arg: LongArg::No, id: b'r' as u16 },
    LongOpt { name: b"stable", arg: LongArg::No, id: b's' as u16 },
    LongOpt { name: b"batch-size", arg: LongArg::Req, id: OID_BATCH },
    LongOpt { name: b"buffer-size", arg: LongArg::Req, id: b'S' as u16 },
    LongOpt { name: b"field-separator", arg: LongArg::Req, id: b't' as u16 },
    LongOpt { name: b"temporary-directory", arg: LongArg::Req, id: b'T' as u16 },
    LongOpt { name: b"unique", arg: LongArg::No, id: b'u' as u16 },
    LongOpt { name: b"zero-terminated", arg: LongArg::No, id: b'z' as u16 },
    LongOpt { name: b"parallel", arg: LongArg::Req, id: OID_PARALLEL },
    LongOpt { name: b"help", arg: LongArg::No, id: OID_HELP },
    LongOpt { name: b"version", arg: LongArg::No, id: OID_VERSION },
];

fn num_err_msg(out: &mut dyn Sink, kind: u8, name: &str, arg: &[u8]) {
    puts(out, "sort: ");
    match kind {
        0 => {
            puts(out, "invalid ");
            puts(out, name);
            puts(out, " argument '");
            putb(out, arg);
            puts(out, "'\n");
        }
        1 => {
            puts(out, "invalid suffix in ");
            puts(out, name);
            puts(out, " argument '");
            putb(out, arg);
            puts(out, "'\n");
        }
        _ => {
            puts(out, name);
            puts(out, " argument '");
            putb(out, arg);
            puts(out, "' too large\n");
        }
    }
}

/// gnulib xstrtoumax-style decimal scan: leading blanks and `+` skipped,
/// returns the end index of the digit run, the value (saturating) and
/// whether it overflowed.
fn scan_uint(s: &[u8]) -> Option<(usize, u64, bool)> {
    let mut i = 0usize;
    while i < s.len() && matches!(s[i], b' ' | b'\t' | b'\n' | 0x0b | 0x0c | b'\r') {
        i += 1;
    }
    if i < s.len() && s[i] == b'+' {
        i += 1;
    }
    let start = i;
    let mut v: u64 = 0;
    let mut ov = false;
    while i < s.len() && s[i].is_ascii_digit() {
        let d = (s[i] - b'0') as u64;
        if v > (u64::MAX - d) / 10 {
            ov = true;
        } else {
            v = v * 10 + d;
        }
        i += 1;
    }
    if i == start {
        return None;
    }
    Some((i, v, ov))
}

fn size_factor_exp(c: u8) -> Option<u32> {
    Some(match c {
        b'k' | b'K' => 1,
        b'm' | b'M' => 2,
        b'g' | b'G' => 3,
        b't' | b'T' => 4,
        b'P' => 5,
        b'E' => 6,
        b'Z' => 7,
        b'Y' => 8,
        _ => return None,
    })
}

fn validate_size(out: &mut dyn Sink, name: &str, s: &[u8]) -> bool {
    let (end, v, ov) = match scan_uint(s) {
        Some(x) => x,
        None => {
            num_err_msg(out, 0, name, s);
            return false;
        }
    };
    let tail = &s[end..];
    let mut exp: u32 = 1; /* default unit is KiB */
    if !tail.is_empty() {
        if tail == b"b" {
            exp = 0;
        } else if tail == b"%" {
            if ov {
                num_err_msg(out, 2, name, s);
                return false;
            }
            return true;
        } else if tail.len() == 1 {
            match size_factor_exp(tail[0]) {
                Some(e) => exp = e,
                None => {
                    num_err_msg(out, 1, name, s);
                    return false;
                }
            }
        } else {
            num_err_msg(out, 1, name, s);
            return false;
        }
    }
    let bits = exp * 10;
    let too_big = ov || (v != 0 && (bits >= 64 || v > (u64::MAX >> bits)));
    if too_big {
        num_err_msg(out, 2, name, s);
        return false;
    }
    true
}

fn validate_batch(out: &mut dyn Sink, s: &[u8]) -> bool {
    let (end, v, ov) = match scan_uint(s) {
        Some(x) => x,
        None => {
            num_err_msg(out, 0, "--batch-size", s);
            return false;
        }
    };
    if end != s.len() {
        num_err_msg(out, 1, "--batch-size", s);
        return false;
    }
    if ov || v > MAX_NMERGE {
        num_err_msg(out, 2, "--batch-size", s);
        puts(out, "sort: maximum --batch-size argument with current rlimit is ");
        write_uint(out, MAX_NMERGE as u32);
        puts(out, "\n");
        return false;
    }
    if v < 2 {
        puts(out, "sort: invalid --batch-size argument '");
        putb(out, s);
        puts(out, "'\n");
        puts(out, "sort: minimum --batch-size argument is '2'\n");
        return false;
    }
    true
}

fn validate_parallel(out: &mut dyn Sink, s: &[u8]) -> bool {
    let (end, v, ov) = match scan_uint(s) {
        Some(x) => x,
        None => {
            num_err_msg(out, 0, "--parallel", s);
            return false;
        }
    };
    if end != s.len() {
        num_err_msg(out, 1, "--parallel", s);
        return false;
    }
    if ov {
        /* GNU overflows its thread count to SIZE_MAX and then fails its
         * buffer allocation; nsh has no threads, report the same error. */
        puts(out, "sort: memory exhausted\n");
        return false;
    }
    if v == 0 {
        puts(out, "sort: number in parallel must be nonzero\n");
        return false;
    }
    true
}

fn argmatch(
    out: &mut dyn Sink,
    optname: &str,
    arg: &[u8],
    words: &[(&[u8], u8)],
    grouped: bool,
) -> Option<u8> {
    for &(w, t) in words {
        if w == arg {
            return Some(t);
        }
    }
    let mut chosen: Option<u8> = None;
    let mut amb = false;
    for &(w, t) in words {
        if w.len() >= arg.len() && &w[..arg.len()] == arg {
            match chosen {
                None => chosen = Some(t),
                Some(ct) if ct != t => amb = true,
                _ => {}
            }
        }
    }
    if chosen.is_some() && !amb {
        return chosen;
    }
    puts(out, "sort: ");
    puts(out, if chosen.is_none() { "invalid" } else { "ambiguous" });
    puts(out, " argument '");
    putb(out, arg);
    puts(out, "' for '--");
    puts(out, optname);
    puts(out, "'\nValid arguments are:\n");
    if grouped {
        puts(out, "  - 'quiet', 'silent'\n  - 'diagnose-first'\n");
    } else {
        for &(w, _) in words {
            puts(out, "  - '");
            putb(out, w);
            puts(out, "'\n");
        }
    }
    try_help(out);
    None
}

fn apply_global_order(f: &mut Flags, c: u8) {
    match c {
        b'b' => f.blanks = true,
        b'd' => f.dict = true,
        b'f' => f.fold = true,
        b'i' => f.nonprint = true,
        b'n' => {
            f.numeric = true;
        }
        b'g' => {
            f.general = true;
        }
        b'h' => {
            f.human = true;
        }
        b'M' => {
            f.month = true;
        }
        b'R' => {
            f.random = true;
        }
        b'V' => {
            f.version_sort = true;
        }
        b'r' => f.reverse = true,
        _ => {}
    }
}

fn set_check_mode(p: &mut Plan, silent: bool, out: &mut dyn Sink) -> Result<(), i32> {
    if p.check && p.silent_check != silent {
        puts(out, "sort: options '-cC' are incompatible\n");
        return Err(2);
    }
    p.check = true;
    p.silent_check = silent;
    Ok(())
}

const SORT_WORDS: [(&[u8], u8); 6] = [
    (b"general-numeric", b'g'),
    (b"human-numeric", b'h'),
    (b"month", b'M'),
    (b"numeric", b'n'),
    (b"random", b'R'),
    (b"version", b'V'),
];

const CHECK_WORDS: [(&[u8], u8); 3] = [
    (b"quiet", b'C'),
    (b"silent", b'C'),
    (b"diagnose-first", b'c'),
];

fn starts_with(w: &[u8], arg: &[u8]) -> bool {
    w.len() >= arg.len() && &w[..arg.len()] == arg
}

fn parse_opts<'a>(cmd: &'a Cmd, out: &mut dyn Sink) -> Result<Plan<'a>, i32> {
    let mut p = Plan::new();
    let mut i = 1usize;
    let mut literal = false;
    while i < cmd.argc {
        let a = cmd.argv[i];
        i += 1;
        /* Obsolete POSIX key syntax `+N[-M]`. */
        if !literal && a.len() > 1 && a[0] == b'+' && a[1].is_ascii_digit() {
            let mut pos = 1usize;
            let n = match parse_decimal_u32(&a, &mut pos) {
                Some(v) if v < 1_000_000 => v,
                _ => {
                    key_err_spec(out, "invalid field specification", &a[1..]);
                    return Err(2);
                }
            };
            let mut key = KeySpec {
                whole: false,
                sf: n + 1,
                sc: 1,
                ef: 0,
                ec: 0,
                local: Flags::empty(),
                has_local: false,
                b_start: false,
                b_end: false,
                legacy: true,
            };
            let mut any = false;
            if !parse_key_letters(&a, &mut pos, &mut key.local, &mut any, 0, &mut key.b_start, &mut key.b_end) || pos != a.len() {
                key_err_spec(out, "invalid field specification", &a[1..]);
                return Err(2);
            }
            key.has_local = any;
            if i < cmd.argc {
                let b = cmd.argv[i];
                if b.len() > 1 && b[0] == b'-' && b[1].is_ascii_digit() {
                    let mut pos2 = 1usize;
                    match parse_decimal_u32(&b, &mut pos2) {
                        Some(m) if m < 1_000_000 => {
                            if !parse_key_letters(&b, &mut pos2, &mut key.local, &mut any, 1, &mut key.b_start, &mut key.b_end) || pos2 != b.len() {
                                key_err_spec(out, "invalid field specification", &b[1..]);
                                return Err(2);
                            }
                            key.has_local = any;
                            key.ef = m;
                            i += 1;
                        }
                        _ => {
                            key_err_spec(out, "invalid field specification", &b[1..]);
                            return Err(2);
                        }
                    }
                }
            }
            if p.nkeys >= MAX_KEYS {
                puts(out, "sort: too many keys\n");
                return Err(2);
            }
            p.keys[p.nkeys] = key;
            p.nkeys += 1;
            continue;
        }
        if literal || a == b"-" || a.len() == 0 || a[0] != b'-' {
            if p.nops >= MAX_ARGS {
                puts(out, "sort: too many operands\n");
                return Err(2);
            }
            p.ops[p.nops] = i - 1;
            p.nops += 1;
            continue;
        }
        if a == b"--" {
            literal = true;
            continue;
        }
        if a.len() > 2 && a[0] == b'-' && a[1] == b'-' {
            let raw = &a[2..];
            let mut eq_at: Option<usize> = None;
            for k in 0..raw.len() {
                if raw[k] == b'=' {
                    eq_at = Some(k);
                    break;
                }
            }
            let name: &[u8] = match eq_at {
                Some(e) => &raw[..e],
                None => raw,
            };
            let eq_val: Option<&'a [u8]> = match eq_at {
                Some(e) => Some(&raw[e + 1..]),
                None => None,
            };
            /* getopt_long resolution: exact match first, then unique
             * prefix; same-id aliases are not ambiguous. */
            let mut opt_idx: Option<usize> = None;
            for (idx, o) in LONG_OPTS.iter().enumerate() {
                if o.name == name {
                    opt_idx = Some(idx);
                    break;
                }
            }
            if opt_idx.is_none() {
                let mut first: Option<usize> = None;
                let mut second: Option<usize> = None;
                let mut same = true;
                let mut count_amb = 0usize;
                for (idx, o) in LONG_OPTS.iter().enumerate() {
                    if starts_with(o.name, name) {
                        if first.is_none() {
                            first = Some(idx);
                        } else if second.is_none() {
                            second = Some(idx);
                        }
                        count_amb += 1;
                        if let Some(fi) = first {
                            if LONG_OPTS[fi].id != o.id || LONG_OPTS[fi].arg != o.arg {
                                same = false;
                            }
                        }
                    }
                }
                if count_amb == 0 {
                    puts(out, "sort: unrecognized option '--");
                    putb(out, raw);
                    puts(out, "'\n");
                    try_help(out);
                    return Err(2);
                }
                if count_amb > 1 && !same {
                    puts(out, "sort: option '--");
                    putb(out, raw);
                    puts(out, "' is ambiguous; possibilities:");
                    for o in LONG_OPTS.iter() {
                        if starts_with(o.name, name) {
                            puts(out, " '--");
                            putb(out, o.name);
                            puts(out, "'");
                        }
                    }
                    puts(out, "\n");
                    try_help(out);
                    return Err(2);
                }
                opt_idx = first;
            }
            let oi = opt_idx.unwrap();
            let opt = &LONG_OPTS[oi];
            if opt.arg == LongArg::No && eq_val.is_some() {
                puts(out, "sort: option '--");
                putb(out, opt.name);
                puts(out, "' doesn't allow an argument\n");
                try_help(out);
                return Err(2);
            }
            let val: Option<&'a [u8]> = if opt.arg == LongArg::Req {
                match eq_val {
                    Some(v) => Some(v),
                    None => {
                        if i >= cmd.argc {
                            puts(out, "sort: option '--");
                            putb(out, opt.name);
                            puts(out, "' requires an argument\n");
                            try_help(out);
                            return Err(2);
                        }
                        let v = cmd.argv[i];
                        i += 1;
                        Some(v)
                    }
                }
            } else {
                eq_val
            };
            match opt.id {
                OID_CHECK => match val {
                    Some(v) => {
                        let t = match argmatch(out, "check", v, &CHECK_WORDS, true) {
                            Some(t) => t,
                            None => return Err(1),
                        };
                        set_check_mode(&mut p, t == b'C', out)?;
                    }
                    None => set_check_mode(&mut p, false, out)?,
                },
                OID_COMPRESS => {
                    let v = val.unwrap();
                    if let Some(prev) = p.compress {
                        if prev != v {
                            puts(out, "sort: multiple compress programs specified\n");
                            return Err(2);
                        }
                    } else {
                        p.compress = Some(v);
                    }
                }
                OID_DEBUG => p.debug = true,
                OID_FILES0 => p.files0 = val,
                OID_RANDOM_SOURCE => {
                    if !set_random_source(&mut p, val.unwrap(), out) {
                        return Err(2);
                    }
                }
                OID_SORT => {
                    let v = val.unwrap();
                    let t = match argmatch(out, "sort", v, &SORT_WORDS, false) {
                        Some(t) => t,
                        None => return Err(1),
                    };
                    apply_global_order(&mut p.global, t);
                }
                OID_BATCH => {
                    if !validate_batch(out, val.unwrap()) {
                        return Err(2);
                    }
                }
                OID_PARALLEL => {
                    if !validate_parallel(out, val.unwrap()) {
                        return Err(2);
                    }
                }
                OID_HELP => p.help = true,
                OID_VERSION => p.version = true,
                _ => {
                    let id = opt.id as u8;
                    match id {
                        b'b' | b'd' | b'f' | b'g' | b'h' | b'i' | b'M' | b'n'
                        | b'r' | b'R' | b'V' => apply_global_order(&mut p.global, id),
                        b's' => p.stable = true,
                        b'u' => p.unique = true,
                        b'z' => p.zero = true,
                        b'm' => p.merge = true,
                        b'c' => set_check_mode(&mut p, false, out)?,
                        b'C' => set_check_mode(&mut p, true, out)?,
                        b'k' => {
                            let v = val.unwrap();
                            if p.nkeys >= MAX_KEYS {
                                puts(out, "sort: too many keys\n");
                                return Err(2);
                            }
                            let k = match parse_keydef(v, out) {
                                Some(k) => k,
                                None => return Err(2),
                            };
                            p.keys[p.nkeys] = k;
                            p.nkeys += 1;
                        }
                        b't' => {
                            if !set_sep(&mut p, val.unwrap(), out) {
                                return Err(2);
                            }
                        }
                        b'o' => {
                            let v = val.unwrap();
                            if let Some(prev) = p.output {
                                if prev != v {
                                    puts(out, "sort: multiple output files specified\n");
                                    return Err(2);
                                }
                            } else {
                                p.output = Some(v);
                            }
                        }
                        b'S' => {
                            if !validate_size(out, "--buffer-size", val.unwrap()) {
                                return Err(2);
                            }
                        }
                        b'T' | b'y' => { /* directory hints / Solaris -y compat: ignored */ }
                        _ => {}
                    }
                }
            }
            continue;
        }
        if a.len() > 1 && a[0] == b'-' {
            let mut j = 1usize;
            while j < a.len() {
                let c = a[j];
                j += 1;
                /* Solaris -y compat: an attached argument (or a separate
                 * all-digit argument) is consumed and ignored; any other
                 * separate word is left for normal operand/option parsing. */
                if c == b'y' {
                    if j < a.len() {
                        j = a.len();
                    } else if i < cmd.argc {
                        let v = cmd.argv[i];
                        if v.iter().all(|b| b.is_ascii_digit()) {
                            i += 1;
                        }
                    } else {
                        short_needs_arg(out, c);
                        return Err(2);
                    }
                    continue;
                }
                let needs = matches!(c, b'k' | b't' | b'o' | b'S' | b'T');
                if needs {
                    let val: &'a [u8];
                    if j < a.len() {
                        val = &a[j..];
                        j = a.len();
                    } else {
                        if i >= cmd.argc {
                            short_needs_arg(out, c);
                            return Err(2);
                        }
                        val = cmd.argv[i];
                        i += 1;
                    }
                    match c {
                        b'k' => {
                            if p.nkeys >= MAX_KEYS {
                                puts(out, "sort: too many keys\n");
                                return Err(2);
                            }
                            let k = match parse_keydef(val, out) {
                                Some(k) => k,
                                None => return Err(2),
                            };
                            p.keys[p.nkeys] = k;
                            p.nkeys += 1;
                        }
                        b't' => {
                            if !set_sep(&mut p, val, out) {
                                return Err(2);
                            }
                        }
                        b'o' => {
                            if let Some(prev) = p.output {
                                if prev != val {
                                    puts(out, "sort: multiple output files specified\n");
                                    return Err(2);
                                }
                            } else {
                                p.output = Some(val);
                            }
                        }
                        b'S' => {
                            if !validate_size(out, "-S", val) {
                                return Err(2);
                            }
                        }
                        _ => { /* -T DIR, -y N: accepted and ignored */ }
                    }
                    continue;
                }
                match c {
                    b'r' | b'n' | b'g' | b'h' | b'M' | b'R' | b'V' | b'u' | b'f'
                    | b'b' | b'd' | b'i' | b's' | b'z' | b'm' => {
                        if c == b'u' {
                            p.unique = true;
                        } else if c == b's' {
                            p.stable = true;
                        } else if c == b'z' {
                            p.zero = true;
                        } else if c == b'm' {
                            p.merge = true;
                        } else {
                            apply_global_order(&mut p.global, c);
                        }
                    }
                    b'c' => set_check_mode(&mut p, false, out)?,
                    b'C' => set_check_mode(&mut p, true, out)?,
                    _ => {
                        bad_short(out, c);
                        return Err(2);
                    }
                }
            }
            continue;
        }
        if p.nops >= MAX_ARGS {
            puts(out, "sort: too many operands\n");
            return Err(2);
        }
        p.ops[p.nops] = i - 1;
        p.nops += 1;
    }
    Ok(p)
}

/* ---- comparison -------------------------------------------------------- */

struct KeyIter<'a> {
    s: &'a [u8],
    i: usize,
    fold: bool,
    dict: bool,
    nonprint: bool,
}

impl<'a> KeyIter<'a> {
    fn new(s: &'a [u8], f: &Flags) -> KeyIter<'a> {
        KeyIter {
            s,
            i: 0,
            fold: f.fold,
            dict: f.dict,
            nonprint: f.nonprint,
        }
    }
    fn next(&mut self) -> Option<u8> {
        while self.i < self.s.len() {
            let mut b = self.s[self.i];
            self.i += 1;
            if self.nonprint && (b < 0x20 || b >= 0x7f) {
                continue;
            }
            if self.dict {
                let ok = b.is_ascii_alphanumeric() || b == b' ' || b == b'\t';
                if !ok {
                    continue;
                }
            }
            if self.fold && b.is_ascii_uppercase() {
                b += 32;
            }
            return Some(b);
        }
        None
    }
}

fn cmp_text(a: &[u8], b: &[u8], f: &Flags) -> i32 {
    let mut ia = KeyIter::new(a, f);
    let mut ib = KeyIter::new(b, f);
    loop {
        match (ia.next(), ib.next()) {
            (None, None) => return 0,
            (None, Some(_)) => return -1,
            (Some(_), None) => return 1,
            (Some(x), Some(y)) => {
                if x < y {
                    return -1;
                }
                if x > y {
                    return 1;
                }
            }
        }
    }
}

fn trim_leading_zeros(s: &[u8]) -> &[u8] {
    let mut i = 0usize;
    while i < s.len() && s[i] == b'0' {
        i += 1;
    }
    &s[i..]
}

fn trim_trailing_zeros(s: &[u8]) -> &[u8] {
    let mut n = s.len();
    while n > 0 && s[n - 1] == b'0' {
        n -= 1;
    }
    &s[..n]
}

struct Num<'a> {
    neg: bool,
    int: &'a [u8],
    frac: &'a [u8],
}

fn parse_num(s: &[u8]) -> Num<'_> {
    let mut i = 0usize;
    while i < s.len() && is_blank(s[i]) {
        i += 1;
    }
    let mut neg = false;
    if i < s.len() && s[i] == b'-' {
        neg = true;
        i += 1;
    }
    let int_start = i;
    while i < s.len() && s[i].is_ascii_digit() {
        i += 1;
    }
    let int_raw = &s[int_start..i];
    let mut frac_raw: &[u8] = b"";
    if i < s.len() && s[i] == b'.' {
        i += 1;
        let frac_start = i;
        while i < s.len() && s[i].is_ascii_digit() {
            i += 1;
        }
        frac_raw = &s[frac_start..i];
    }
    let int = trim_leading_zeros(int_raw);
    let frac = trim_trailing_zeros(frac_raw);
    if int.is_empty() && frac.is_empty() {
        neg = false;
    }
    Num { neg, int, frac }
}

fn cmp_mag(a: &Num, b: &Num) -> i32 {
    if a.int.len() != b.int.len() {
        return if a.int.len() < b.int.len() { -1 } else { 1 };
    }
    for k in 0..a.int.len() {
        if a.int[k] != b.int[k] {
            return if a.int[k] < b.int[k] { -1 } else { 1 };
        }
    }
    let n = a.frac.len().max(b.frac.len());
    for k in 0..n {
        let x = if k < a.frac.len() { a.frac[k] } else { b'0' };
        let y = if k < b.frac.len() { b.frac[k] } else { b'0' };
        if x != y {
            return if x < y { -1 } else { 1 };
        }
    }
    0
}

fn cmp_num(a: &[u8], b: &[u8]) -> i32 {
    let na = parse_num(a);
    let nb = parse_num(b);
    if na.neg != nb.neg {
        return if na.neg { -1 } else { 1 };
    }
    let m = cmp_mag(&na, &nb);
    if na.neg {
        -m
    } else {
        m
    }
}

/// GNU sort's `find_unit_order`: the magnitude of the K/M/G/T/P/E/Z/Y suffix
/// immediately after a decimal number, negated when the number starts with
/// `-`. Only a digit greater than `'0'` anywhere in the integer/fraction
/// activates the suffix (`0K` has order 0, `0.5K` has order 1), and only
/// `k`/`K` are case-insensitive; other lowercase suffixes are unknown.
fn human_unit_order(s: &[u8]) -> i32 {
    let mut i = 0usize;
    let neg = !s.is_empty() && s[0] == b'-';
    if neg {
        i = 1;
    }
    let mut max_digit = 0u8;
    while i < s.len() && s[i].is_ascii_digit() {
        if s[i] > max_digit {
            max_digit = s[i];
        }
        i += 1;
    }
    if i < s.len() && s[i] == b'.' {
        i += 1;
        while i < s.len() && s[i].is_ascii_digit() {
            if s[i] > max_digit {
                max_digit = s[i];
            }
            i += 1;
        }
    }
    if max_digit <= b'0' || i >= s.len() {
        return 0;
    }
    let order = match s[i] {
        b'K' | b'k' => 1,
        b'M' => 2,
        b'G' => 3,
        b'T' => 4,
        b'P' => 5,
        b'E' => 6,
        b'Z' => 7,
        b'Y' => 8,
        _ => 0,
    };
    if neg {
        -order
    } else {
        order
    }
}

/// `sort -h`: unit magnitude first (with negative numbers getting negative
/// orders), then the decimal value ignoring the suffix, exactly like GNU's
/// `human_numcompare` (`diff = find_unit_order(a) - find_unit_order(b)`
/// followed by `strnumcmp`). This means `1536K` sorts before `1.0001M`.
fn cmp_human(a: &[u8], b: &[u8]) -> i32 {
    let mut ia = 0usize;
    while ia < a.len() && is_blank(a[ia]) {
        ia += 1;
    }
    let mut ib = 0usize;
    while ib < b.len() && is_blank(b[ib]) {
        ib += 1;
    }
    let oa = human_unit_order(&a[ia..]);
    let ob = human_unit_order(&b[ib..]);
    if oa != ob {
        return if oa < ob { -1 } else { 1 };
    }
    cmp_num(&a[ia..], &b[ib..])
}

/// GNU `getmonth`: skip leading blanks, then match the first three bytes
/// case-insensitively against an English month abbreviation; `0` means
/// unknown, otherwise 1..12. Anything after the third letter is ignored.
fn month_value(s: &[u8]) -> i32 {
    let mut i = 0usize;
    while i < s.len() && is_blank(s[i]) {
        i += 1;
    }
    if s.len() - i < 3 {
        return 0;
    }
    let up = |c: u8| -> u8 {
        if c.is_ascii_lowercase() {
            c - 32
        } else {
            c
        }
    };
    let a = up(s[i]);
    let b = up(s[i + 1]);
    let c = up(s[i + 2]);
    match (a, b, c) {
        (b'J', b'A', b'N') => 1,
        (b'F', b'E', b'B') => 2,
        (b'M', b'A', b'R') => 3,
        (b'A', b'P', b'R') => 4,
        (b'M', b'A', b'Y') => 5,
        (b'J', b'U', b'N') => 6,
        (b'J', b'U', b'L') => 7,
        (b'A', b'U', b'G') => 8,
        (b'S', b'E', b'P') => 9,
        (b'O', b'C', b'T') => 10,
        (b'N', b'O', b'V') => 11,
        (b'D', b'E', b'C') => 12,
        _ => 0,
    }
}

fn cmp_month(a: &[u8], b: &[u8]) -> i32 {
    month_value(a) - month_value(b)
}

/// Match GNU coreutils 8.32 `match_suffix`: return the start offset of the
/// longest suffix matching `(\.[A-Za-z~][A-Za-z0-9~]*)*$`, or `None`.
fn version_match_suffix(s: &[u8]) -> Option<usize> {
    let mut matched: Option<usize> = None;
    let mut read_alpha = false;
    let mut i = 0usize;
    while i < s.len() {
        let c = s[i];
        if read_alpha {
            read_alpha = false;
            if !c.is_ascii_alphabetic() && c != b'~' {
                matched = None;
            }
        } else if c == b'.' {
            read_alpha = true;
            if matched.is_none() {
                matched = Some(i);
            }
        } else if !c.is_ascii_alphanumeric() && c != b'~' {
            matched = None;
        }
        i += 1;
    }
    matched
}

/// GNU 8.32 `filevercmp` byte order: digits first, letters by byte value,
/// `~` before end-of-string, and every other byte after letters.
fn version_order(c: u8) -> i32 {
    if c.is_ascii_digit() {
        0
    } else if c.is_ascii_alphabetic() {
        c as i32
    } else if c == b'~' {
        -1
    } else {
        c as i32 + 256
    }
}

/// GNU coreutils 8.32 `verrevcmp` with leading-zero folding on numeric runs.
fn verrevcmp(s1: &[u8], s2: &[u8]) -> i32 {
    let (mut p1, mut p2) = (0usize, 0usize);
    while p1 < s1.len() || p2 < s2.len() {
        let mut first_diff = 0i32;
        while (p1 < s1.len() && !s1[p1].is_ascii_digit())
            || (p2 < s2.len() && !s2[p2].is_ascii_digit())
        {
            let c1 = if p1 == s1.len() { 0 } else { version_order(s1[p1]) };
            let c2 = if p2 == s2.len() { 0 } else { version_order(s2[p2]) };
            if c1 != c2 {
                return c1 - c2;
            }
            p1 += 1;
            p2 += 1;
        }
        while p1 < s1.len() && s1[p1] == b'0' {
            p1 += 1;
        }
        while p2 < s2.len() && s2[p2] == b'0' {
            p2 += 1;
        }
        while p1 < s1.len()
            && p2 < s2.len()
            && s1[p1].is_ascii_digit()
            && s2[p2].is_ascii_digit()
        {
            if first_diff == 0 {
                first_diff = s1[p1] as i32 - s2[p2] as i32;
            }
            p1 += 1;
            p2 += 1;
        }
        if p1 < s1.len() && s1[p1].is_ascii_digit() {
            return 1;
        }
        if p2 < s2.len() && s2[p2].is_ascii_digit() {
            return -1;
        }
        if first_diff != 0 {
            return first_diff;
        }
    }
    0
}

/// GNU coreutils 8.32 `filevercmp`: empty and hidden-file special cases,
/// file-suffix cut, dpkg `verrevcmp`, and raw `strcmp` tie-break so two
/// different strings never compare equal (e.g. `file01` < `file1`).
fn cmp_version(a: &[u8], b: &[u8]) -> i32 {
    let simple_cmp = cmp_raw(a, b);
    if simple_cmp == 0 {
        return 0;
    }
    if a.is_empty() {
        return -1;
    }
    if b.is_empty() {
        return 1;
    }
    if a == b"." {
        return -1;
    }
    if b == b"." {
        return 1;
    }
    if a == b".." {
        return -1;
    }
    if b == b".." {
        return 1;
    }
    if a[0] == b'.' && b[0] != b'.' {
        return -1;
    }
    if a[0] != b'.' && b[0] == b'.' {
        return 1;
    }
    let (sa, sb) = if a[0] == b'.' && b[0] == b'.' {
        (&a[1..], &b[1..])
    } else {
        (a, b)
    };
    let asuf = version_match_suffix(sa);
    let bsuf = version_match_suffix(sb);
    let mut alen = asuf.unwrap_or(sa.len());
    let mut blen = bsuf.unwrap_or(sb.len());
    if (asuf.is_some() || bsuf.is_some()) && alen == blen && sa[..alen] == sb[..blen] {
        alen = sa.len();
        blen = sb.len();
    }
    let result = verrevcmp(&sa[..alen], &sb[..blen]);
    if result == 0 {
        simple_cmp
    } else {
        result
    }
}

#[derive(Clone, Copy)]
enum GNum {
    Invalid,
    NaN,
    NegInf,
    Finite(f64),
    PosInf,
}

fn pow10(n: u32) -> f64 {
    let mut base = 10.0f64;
    let mut acc = 1.0f64;
    let mut e = n;
    while e > 0 {
        if e & 1 == 1 {
            acc *= base;
        }
        base *= base;
        e >>= 1;
    }
    acc
}

fn pow2(n: u32) -> f64 {
    let mut base = 2.0f64;
    let mut acc = 1.0f64;
    let mut e = n;
    while e > 0 {
        if e & 1 == 1 {
            acc *= base;
        }
        base *= base;
        e >>= 1;
    }
    acc
}

fn lower_ascii(b: u8) -> u8 {
    if b.is_ascii_uppercase() { b + 32 } else { b }
}

fn starts_ci(s: &[u8], pat: &[u8]) -> bool {
    if s.len() < pat.len() {
        return false;
    }
    let mut i = 0usize;
    while i < pat.len() {
        if lower_ascii(s[i]) != pat[i] {
            return false;
        }
        i += 1;
    }
    true
}

fn parse_general(s: &[u8]) -> GNum {
    let mut i = 0usize;
    while i < s.len() && is_blank(s[i]) {
        i += 1;
    }
    if i >= s.len() {
        return GNum::Invalid;
    }
    let mut neg = false;
    if s[i] == b'+' || s[i] == b'-' {
        neg = s[i] == b'-';
        i += 1;
    }
    if i >= s.len() {
        return GNum::Invalid;
    }
    let rest = &s[i..];
    if starts_ci(rest, b"nan") {
        return GNum::NaN;
    }
    if starts_ci(rest, b"inf") {
        return if neg { GNum::NegInf } else { GNum::PosInf };
    }
    /* hexadecimal floating constant: 0x[hex][.hex][p[+-]dec] */
    if rest.len() >= 2 && rest[0] == b'0' && (rest[1] == b'x' || rest[1] == b'X') {
        let mut j = 2usize;
        let mut mant = 0.0f64;
        let mut any = false;
        let mut frac_digits = 0i32;
        while j < rest.len() {
            let b = rest[j];
            let d = if b.is_ascii_digit() {
                (b - b'0') as u32
            } else if (b'a'..=b'f').contains(&b) {
                (b - b'a' + 10) as u32
            } else if (b'A'..=b'F').contains(&b) {
                (b - b'A' + 10) as u32
            } else {
                break;
            };
            any = true;
            mant = mant * 16.0 + d as f64;
            j += 1;
        }
        if j < rest.len() && rest[j] == b'.' {
            j += 1;
            while j < rest.len() {
                let b = rest[j];
                let d = if b.is_ascii_digit() {
                    (b - b'0') as u32
                } else if (b'a'..=b'f').contains(&b) {
                    (b - b'a' + 10) as u32
                } else if (b'A'..=b'F').contains(&b) {
                    (b - b'A' + 10) as u32
                } else {
                    break;
                };
                any = true;
                mant = mant * 16.0 + d as f64;
                frac_digits += 1;
                j += 1;
            }
        }
        if !any {
            return GNum::Finite(if neg { -0.0 } else { 0.0 });
        }
        let mut exp2 = -frac_digits * 4;
        if j < rest.len() && (rest[j] == b'p' || rest[j] == b'P') {
            let mut k = j + 1;
            let mut eneg = false;
            if k < rest.len() && (rest[k] == b'+' || rest[k] == b'-') {
                eneg = rest[k] == b'-';
                k += 1;
            }
            let estart = k;
            let mut ev: i64 = 0;
            while k < rest.len() && rest[k].is_ascii_digit() {
                ev = (ev * 10 + (rest[k] - b'0') as i64).min(100000);
                k += 1;
            }
            if k > estart {
                if eneg {
                    ev = -ev;
                }
                exp2 = exp2.saturating_add(ev as i32);
            }
        }
        let v = if exp2 >= 0 {
            if exp2 > 1024 {
                f64::INFINITY
            } else {
                mant * pow2(exp2 as u32)
            }
        } else if exp2 < -1074 {
            0.0
        } else {
            mant / pow2((-exp2) as u32)
        };
        return GNum::Finite(if neg { -v } else { v });
    }
    /* decimal constant, with optional fraction and exponent */
    let mut j = 0usize;
    let mut mant = 0.0f64;
    let mut sig = 0usize;
    let mut frac_digits = 0i32;
    let mut any = false;
    while j < rest.len() && rest[j].is_ascii_digit() {
        any = true;
        if sig < 19 {
            mant = mant * 10.0 + (rest[j] - b'0') as f64;
            sig += 1;
        } else {
            frac_digits -= 1;
        }
        j += 1;
    }
    if j < rest.len() && rest[j] == b'.' {
        j += 1;
        while j < rest.len() && rest[j].is_ascii_digit() {
            any = true;
            if sig < 19 {
                mant = mant * 10.0 + (rest[j] - b'0') as f64;
                sig += 1;
            }
            frac_digits += 1;
            j += 1;
        }
    }
    if !any {
        return GNum::Invalid;
    }
    let mut exp10 = -frac_digits;
    if j < rest.len() && (rest[j] == b'e' || rest[j] == b'E') {
        let mut k = j + 1;
        let mut eneg = false;
        if k < rest.len() && (rest[k] == b'+' || rest[k] == b'-') {
            eneg = rest[k] == b'-';
            k += 1;
        }
        let estart = k;
        let mut ev: i64 = 0;
        while k < rest.len() && rest[k].is_ascii_digit() {
            ev = (ev * 10 + (rest[k] - b'0') as i64).min(100000);
            k += 1;
        }
        if k > estart {
            if eneg {
                ev = -ev;
            }
            exp10 = exp10.saturating_add(ev as i32);
        }
    }
    let v = if exp10 >= 0 {
        if exp10 > 308 {
            if mant == 0.0 { 0.0 } else { f64::INFINITY }
        } else {
            mant * pow10(exp10 as u32)
        }
    } else if exp10 < -324 {
        0.0
    } else {
        mant / pow10((-exp10) as u32)
    };
    GNum::Finite(if neg { -v } else { v })
}

fn cmp_general(a: &[u8], b: &[u8]) -> i32 {
    let x = parse_general(a);
    let y = parse_general(b);
    let rank = |g: GNum| -> u8 {
        match g {
            GNum::Invalid => 0,
            GNum::NaN => 1,
            GNum::NegInf => 2,
            GNum::Finite(_) => 3,
            GNum::PosInf => 4,
        }
    };
    let rx = rank(x);
    let ry = rank(y);
    if rx != ry {
        return if rx < ry { -1 } else { 1 };
    }
    match (x, y) {
        (GNum::Finite(fa), GNum::Finite(fb)) => {
            if fa < fb { -1 } else if fa > fb { 1 } else { 0 }
        }
        _ => 0,
    }
}

fn cmp_random(a: &[u8], b: &[u8], seed: &[u8; 16]) -> i32 {
    let mut ha = Md5::new();
    ha.update(seed);
    ha.update(a);
    let da = ha.finish();
    let mut hb = Md5::new();
    hb.update(seed);
    hb.update(b);
    let db = hb.finish();
    let mut k = 0usize;
    while k < 16 {
        if da[k] != db[k] {
            return if da[k] < db[k] { -1 } else { 1 };
        }
        k += 1;
    }
    cmp_raw(a, b)
}

fn cmp_key_slice(a: &[u8], b: &[u8], f: &Flags, seed: &[u8; 16]) -> i32 {
    if f.random {
        return cmp_random(a, b, seed);
    }
    if f.month {
        return cmp_month(a, b);
    }
    if f.version_sort {
        return cmp_version(a, b);
    }
    if f.human {
        return cmp_human(a, b);
    }
    if f.general {
        return cmp_general(a, b);
    }
    if f.numeric {
        cmp_num(a, b)
    } else {
        cmp_text(a, b, f)
    }
}

/* Field bounds with `-t SEP`: fields are split on each separator (empty
 * fields included) and never contain the separator. */
/* Exact ports of GNU sort's begfield()/limfield() (C locale).  A notable
 * consequence is that a character offset is measured from the start of the
 * line/field into the rest of the line, not clamped to the end of the
 * field, so -k 1,1.2 -t : on "a:b" includes the ':' as the second byte, and
 * -k 1.2 -t . on ".a" starts at 'a'.  The earlier code clamped both offsets
 * to the field end, giving wrong keys for character-offset specs. */
fn begfield(line: &[u8], k: &KeySpec, skipsblanks: bool, sep: Option<u8>) -> usize {
    let lim = line.len();
    let mut ptr = 0usize;
    let mut sword = k.sf.saturating_sub(1);
    match sep {
        Some(tab) => {
            while ptr < lim && sword > 0 {
                sword -= 1;
                let mut q = ptr;
                while q < lim && line[q] != tab {
                    q += 1;
                }
                ptr = q;
                if ptr < lim {
                    ptr += 1;
                }
            }
        }
        None => {
            while ptr < lim && sword > 0 {
                sword -= 1;
                while ptr < lim && is_blank(line[ptr]) {
                    ptr += 1;
                }
                while ptr < lim && !is_blank(line[ptr]) {
                    ptr += 1;
                }
            }
        }
    }
    if skipsblanks {
        while ptr < lim && is_blank(line[ptr]) {
            ptr += 1;
        }
    }
    let off = (k.sc.saturating_sub(1)) as usize;
    if off < lim - ptr {
        ptr += off;
    } else {
        ptr = lim;
    }
    ptr
}

fn limfield(line: &[u8], k: &KeySpec, skipeblanks: bool, sep: Option<u8>) -> usize {
    let lim = line.len();
    let mut ptr = 0usize;
    let echar = k.ec as usize;
    let mut eword = k.ef.saturating_sub(1);
    if echar == 0 {
        /* GNU does eword++ when there is no character offset: skip the
           entire end field, leaving ptr just past it (separator excluded
           with -t, trailing blanks excluded in blank mode). */
        eword += 1;
        match sep {
            Some(tab) => {
                while ptr < lim && eword > 0 {
                    eword -= 1;
                    let mut q = ptr;
                    while q < lim && line[q] != tab {
                        q += 1;
                    }
                    ptr = q;
                    if ptr < lim && (eword != 0 || echar != 0) {
                        ptr += 1;
                    }
                }
            }
            None => {
                while ptr < lim && eword > 0 {
                    eword -= 1;
                    while ptr < lim && is_blank(line[ptr]) {
                        ptr += 1;
                    }
                    while ptr < lim && !is_blank(line[ptr]) {
                        ptr += 1;
                    }
                }
            }
        }
        return ptr;
    }
    /* With a character offset, move ptr to the start of the end field,
       optionally skip blanks there, then advance echar bytes, clamped only
       to the end of the line. */
    match sep {
        Some(tab) => {
            while ptr < lim && eword > 0 {
                eword -= 1;
                let mut q = ptr;
                while q < lim && line[q] != tab {
                    q += 1;
                }
                ptr = q;
                if ptr < lim && (eword != 0 || echar != 0) {
                    ptr += 1;
                }
            }
        }
        None => {
            while ptr < lim && eword > 0 {
                eword -= 1;
                while ptr < lim && is_blank(line[ptr]) {
                    ptr += 1;
                }
                while ptr < lim && !is_blank(line[ptr]) {
                    ptr += 1;
                }
            }
        }
    }
    if skipeblanks {
        while ptr < lim && is_blank(line[ptr]) {
            ptr += 1;
        }
    }
    if echar < lim - ptr {
        ptr += echar;
    } else {
        ptr = lim;
    }
    ptr
}

fn key_range(line: &[u8], k: &KeySpec, f: &Flags, sep: Option<u8>) -> (usize, usize) {
    if k.whole {
        let mut start = 0usize;
        if f.blanks {
            while start < line.len() && is_blank(line[start]) {
                start += 1;
            }
        }
        return (start, line.len());
    }
    let mut s = begfield(line, k, f.blanks, sep);
    let mut end = if k.ef == 0 {
        line.len()
    } else {
        limfield(line, k, f.blanks, sep)
    };
    if end < s {
        end = s;
    }
    if s > line.len() {
        s = line.len();
    }
    if end > line.len() {
        end = line.len();
    }
    (s, end)
}

fn cmp_keys_bytes(a: &[u8], b: &[u8], plan: &Plan) -> i32 {
    if plan.nkeys == 0 {
        let k = KeySpec::default_key();
        let f = plan.effective(&k);
        let (sa, ea) = key_range(a, &k, &f, plan.sep);
        let (sb, eb) = key_range(b, &k, &f, plan.sep);
        let mut c = cmp_key_slice(&a[sa..ea], &b[sb..eb], &f, &plan.random_seed);
        if f.reverse {
            c = -c;
        }
        return c;
    }
    let mut ki = 0usize;
    while ki < plan.nkeys {
        let k = plan.keys[ki];
        let f = plan.effective(&k);
        let (sa, ea) = key_range(a, &k, &f, plan.sep);
        let (sb, eb) = key_range(b, &k, &f, plan.sep);
        let mut c = cmp_key_slice(&a[sa..ea], &b[sb..eb], &f, &plan.random_seed);
        if f.reverse {
            c = -c;
        }
        if c != 0 {
            return c;
        }
        ki += 1;
    }
    0
}

fn cmp_raw(a: &[u8], b: &[u8]) -> i32 {
    let n = a.len().min(b.len());
    for k in 0..n {
        if a[k] != b[k] {
            return if a[k] < b[k] { -1 } else { 1 };
        }
    }
    if a.len() < b.len() {
        -1
    } else if a.len() > b.len() {
        1
    } else {
        0
    }
}

fn cmp_sort_lines(a: usize, b: usize, plan: &Plan) -> i32 {
    let la = line_slice(a);
    let lb = line_slice(b);
    let mut c = cmp_keys_bytes(la, lb, plan);
    if c != 0 {
        return c;
    }
    if !plan.unique && !plan.stable {
        c = cmp_raw(la, lb);
        if plan.global.reverse {
            c = -c;
        }
        if c != 0 {
            return c;
        }
    }
    if a < b {
        -1
    } else if a > b {
        1
    } else {
        0
    }
}

/* ---- heapsort ---------------------------------------------------------- */

fn sift_down(order: *mut u16, start: usize, end: usize, plan: &Plan) {
    let mut root = start;
    loop {
        let mut child = root * 2 + 1;
        if child >= end {
            break;
        }
        unsafe {
            if child + 1 < end
                && cmp_sort_lines(*order.add(child) as usize, *order.add(child + 1) as usize, plan) < 0
            {
                child += 1;
            }
            if cmp_sort_lines(*order.add(root) as usize, *order.add(child) as usize, plan) < 0 {
                let tmp = *order.add(root);
                *order.add(root) = *order.add(child);
                *order.add(child) = tmp;
                root = child;
            } else {
                break;
            }
        }
    }
}

fn sort_indices(n: usize, plan: &Plan) {
    let order = STORE.order.get() as *mut u16;
    for i in 0..n {
        order_set(i, i as u16);
    }
    if n < 2 {
        return;
    }
    let mut start = (n - 2) / 2;
    loop {
        sift_down(order, start, n, plan);
        if start == 0 {
            break;
        }
        start -= 1;
    }
    let mut end = n - 1;
    while end > 0 {
        unsafe {
            let tmp = *order.add(0);
            *order.add(0) = *order.add(end);
            *order.add(end) = tmp;
        }
        end -= 1;
        sift_down(order, 0, end + 1, plan);
    }
}

/* ---- k-way merge (`-m`) ------------------------------------------------ */

/* GNU `sort -m` never reorders lines inside a single input: it keeps one
 * cursor per source and repeatedly emits the smallest pending head.  Sources
 * are contiguous in STORE.lines because they are loaded one file at a time,
 * so the next cursor entry is simply index + 1 while its src is unchanged.
 * This also preserves unsorted input order for a single file (GNU copies it
 * verbatim) and reproduces GNU's behavior on out-of-order multi-file input
 * when a source's next line has to be peeked at mid-merge. */
fn merge_indices(n: usize, nsources: usize, plan: &Plan) {
    let order = STORE.order.get() as *mut u16;
    let heads = STORE.mheads.get() as *mut u16;
    if nsources == 0 || nsources > MAX_LINES {
        sort_indices(n, plan);
        return;
    }
    let mut s = 0usize;
    while s < nsources {
        unsafe {
            *heads.add(s) = u16::MAX;
        }
        s += 1;
    }
    let mut i = 0usize;
    while i < n {
        let src = line_rec(i).src as usize;
        if src < nsources && unsafe { *heads.add(src) } == u16::MAX {
            unsafe {
                *heads.add(src) = i as u16;
            }
        }
        i += 1;
    }
    let mut pos = 0usize;
    while pos < n {
        let mut best_s = usize::MAX;
        s = 0;
        while s < nsources {
            let h = unsafe { *heads.add(s) };
            if h != u16::MAX {
                if best_s == usize::MAX
                    || cmp_sort_lines(h as usize, unsafe { *heads.add(best_s) } as usize, plan) < 0
                {
                    best_s = s;
                }
            }
            s += 1;
        }
        if best_s == usize::MAX {
            break;
        }
        let idx = unsafe { *heads.add(best_s) } as usize;
        unsafe {
            *order.add(pos) = idx as u16;
        }
        pos += 1;
        let next = idx + 1;
        if next < n && line_rec(next).src as usize == best_s {
            unsafe {
                *heads.add(best_s) = next as u16;
            }
        } else {
            unsafe {
                *heads.add(best_s) = u16::MAX;
            }
        }
    }
}

/* ---- output and check mode --------------------------------------------- */

fn write_delim(out: &mut dyn Sink, b: &[u8], delim: u8) {
    out.write(b);
    out.write(&[delim]);
}

fn default_key_compare_flags(f: &Flags) -> bool {
    !(f.fold
        || f.blanks
        || f.numeric
        || f.general
        || f.human
        || f.month
        || f.version_sort
        || f.random
        || f.dict
        || f.nonprint)
}

fn key_is_numeric(f: &Flags) -> bool {
    f.numeric || f.general || f.human
}

fn debug_unit_order(c: u8) -> u8 {
    match c {
        b'K' | b'k' => 1,
        b'M' => 2,
        b'G' => 3,
        b'T' => 4,
        b'P' => 5,
        b'E' => 6,
        b'Z' => 7,
        b'Y' => 8,
        _ => 0,
    }
}

fn raw_num_end(s: &[u8]) -> (usize, u8) {
    let mut i = 0usize;
    let mut maxd = 0u8;
    while i < s.len() && s[i].is_ascii_digit() {
        if s[i] > maxd {
            maxd = s[i];
        }
        i += 1;
    }
    if i < s.len() && s[i] == b'.' {
        i += 1;
        while i < s.len() && s[i].is_ascii_digit() {
            if s[i] > maxd {
                maxd = s[i];
            }
            i += 1;
        }
    }
    (i, maxd)
}

fn ci_prefix(s: &[u8], word: &[u8]) -> bool {
    if s.len() < word.len() {
        return false;
    }
    for i in 0..word.len() {
        if s[i].to_ascii_lowercase() != word[i].to_ascii_lowercase() {
            return false;
        }
    }
    true
}

/* Length of the prefix of S accepted by strtold ("C" locale). */
fn general_prefix_len(s: &[u8]) -> usize {
    let mut i = 0usize;
    if i < s.len() && (s[i] == b'+' || s[i] == b'-') {
        i += 1;
    }
    if ci_prefix(&s[i..], b"infinity") {
        return i + 8;
    }
    if ci_prefix(&s[i..], b"inf") {
        return i + 3;
    }
    if ci_prefix(&s[i..], b"nan") {
        let mut j = i + 3;
        if j < s.len() && s[j] == b'(' {
            let mut k = j + 1;
            while k < s.len() && (s[k].is_ascii_alphanumeric() || s[k] == b'_') {
                k += 1;
            }
            if k < s.len() && s[k] == b')' {
                j = k + 1;
            }
        }
        return j;
    }
    if i + 1 < s.len() && s[i] == b'0' && (s[i + 1] == b'x' || s[i + 1] == b'X') {
        let mut j = i + 2;
        let mut any = false;
        while j < s.len() && s[j].is_ascii_hexdigit() {
            j += 1;
            any = true;
        }
        if j < s.len() && s[j] == b'.' {
            j += 1;
            while j < s.len() && s[j].is_ascii_hexdigit() {
                j += 1;
                any = true;
            }
        }
        if !any {
            return i + 1;
        }
        if j < s.len() && (s[j] == b'p' || s[j] == b'P') {
            let save = j;
            j += 1;
            if j < s.len() && (s[j] == b'+' || s[j] == b'-') {
                j += 1;
            }
            let ds = j;
            while j < s.len() && s[j].is_ascii_digit() {
                j += 1;
            }
            if j == ds {
                j = save;
            }
        }
        return j;
    }
    let mut j = i;
    let mut any = false;
    while j < s.len() && s[j].is_ascii_digit() {
        j += 1;
        any = true;
    }
    if j < s.len() && s[j] == b'.' {
        j += 1;
        while j < s.len() && s[j].is_ascii_digit() {
            j += 1;
            any = true;
        }
    }
    if !any {
        return i;
    }
    let mut k = j;
    if k < s.len() && (s[k] == b'e' || s[k] == b'E') {
        k += 1;
        if k < s.len() && (s[k] == b'+' || s[k] == b'-') {
            k += 1;
        }
        let ds = k;
        while k < s.len() && s[k].is_ascii_digit() {
            k += 1;
        }
        if k > ds {
            j = k;
        }
    }
    j
}

fn debug_width(s: &[u8]) -> usize {
    let mut w = 0usize;
    for &b in s {
        if b == b'\t' {
            w += 1;
        } else if b >= 0x20 && b != 0x7f {
            w += 1;
        }
    }
    w
}

fn debug_underline(
    line: &[u8],
    k: Option<&KeySpec>,
    f: &Flags,
    skips: bool,
    skipe: bool,
    sep: Option<u8>,
    out: &mut dyn Sink,
) {
    let mut beg: usize;
    let mut lim: usize;
    let whole = matches!(k, Some(kk) if kk.whole);
    match k {
        None => {
            beg = 0;
            lim = line.len();
        }
        Some(kk) => {
            if kk.whole {
                beg = 0;
            } else {
                beg = begfield(line, kk, skips, sep);
            }
            if kk.whole || kk.ef == 0 {
                lim = line.len();
            } else {
                lim = limfield(line, kk, skipe, sep);
            }
            if (whole && skips) || f.month || key_is_numeric(f) {
                let mut tlim = lim;
                if lim < beg {
                    /* Tighter limit stays before the field start. */
                } else if lim == beg {
                    tlim = beg;
                } else {
                    while beg < lim && is_blank(line[beg]) {
                        beg += 1;
                    }
                    if f.month {
                        if lim - beg >= 3 && month_value(&line[beg..beg + 3]) > 0 {
                            tlim = beg + 3;
                        } else {
                            tlim = beg;
                        }
                    } else if f.general {
                        tlim = beg + general_prefix_len(&line[beg..lim]);
                    } else if f.numeric || f.human {
                        let p0 = if beg < lim && line[beg] == b'-' {
                            beg + 1
                        } else {
                            beg
                        };
                        let (pos, maxd) = raw_num_end(&line[p0..lim]);
                        if maxd >= b'0' {
                            let mut t = p0 + pos;
                            if f.human && t < lim && debug_unit_order(line[t]) != 0 {
                                t += 1;
                            }
                            tlim = t;
                        } else {
                            tlim = beg;
                        }
                    }
                }
                lim = tlim;
            }
        }
    }
    let offset = debug_width(&line[..beg.min(line.len())]);
    let width = if lim > beg {
        debug_width(&line[beg.min(line.len())..lim.min(line.len())])
    } else {
        0
    };
    let mut i = 0usize;
    while i < offset {
        putb(out, &[b' ']);
        i += 1;
    }
    if width == 0 {
        puts(out, "^ no match for key\n");
    } else {
        let mut j = 0usize;
        while j < width {
            putb(out, &[b'_']);
            j += 1;
        }
        putb(out, &[b'\n']);
    }
}

fn check_ordering_compat(plan: &Plan, out: &mut dyn Sink) -> bool {
    let mut check_one = |f: &Flags| -> bool {
        let mut count = 0u32;
        if f.numeric { count += 1; }
        if f.general { count += 1; }
        if f.human { count += 1; }
        if f.month { count += 1; }
        if f.version_sort || f.random || f.dict || f.nonprint { count += 1; }
        if count <= 1 {
            return true;
        }
        let mut opts = [0u8; 12];
        let mut n = 0usize;
        if f.dict { opts[n] = b'd'; n += 1; }
        if f.fold { opts[n] = b'f'; n += 1; }
        if f.general { opts[n] = b'g'; n += 1; }
        if f.human { opts[n] = b'h'; n += 1; }
        if f.nonprint && !f.dict { opts[n] = b'i'; n += 1; }
        if f.month { opts[n] = b'M'; n += 1; }
        if f.numeric { opts[n] = b'n'; n += 1; }
        if f.random { opts[n] = b'R'; n += 1; }
        if f.version_sort { opts[n] = b'V'; n += 1; }
        puts(out, "sort: options '-");
        putb(out, &opts[..n]);
        puts(out, "' are incompatible\n");
        false
    };
    if plan.nkeys == 0 {
        if default_key_compare_flags(&plan.global) {
            return true;
        }
        return check_one(&plan.global);
    }
    let mut ki = 0usize;
    while ki < plan.nkeys {
        let f = plan.effective(&plan.keys[ki]);
        if !check_one(&f) {
            return false;
        }
        ki += 1;
    }
    true
}

fn debug_warnings(plan: &Plan, out: &mut dyn Sink) {
    if plan.nkeys == 0 {
        return;
    }
    let g = plan.global;
    let mut ug_dict = g.dict;
    let mut ug_nonprint = !g.dict && g.nonprint;
    let mut ug_fold = g.fold;
    let mut ug_gen = g.general;
    let mut ug_hum = g.human;
    let mut ug_month = g.month;
    let mut ug_num = g.numeric;
    let mut ug_rand = g.random;
    let mut ug_ver = g.version_sort;
    let mut ug_skips = g.blanks;
    let mut ug_skipe = g.blanks;
    let mut ug_rev = g.reverse;
    let mut keynum = 1u32;
    let mut ki = 0usize;
    while ki < plan.nkeys {
        let k = plan.keys[ki];
        let f = plan.effective(&k);
        if k.legacy {
            puts(out, "sort: obsolescent key '+");
            write_uint(out, k.sf.saturating_sub(1));
            if k.ef != 0 {
                puts(out, " -");
                write_uint(out, k.ef);
            }
            puts(out, "' used; consider '-k ");
            write_uint(out, k.sf);
            if k.ef != 0 {
                putb(out, &[b',']);
                write_uint(out, k.ef);
            }
            puts(out, "' instead\n");
        }
        let zero_width = k.ef != 0 && k.ef < k.sf;
        if zero_width {
            puts(out, "sort: key ");
            write_uint(out, keynum);
            puts(out, " has zero width and will be ignored\n");
        }
        let (skips, skipe) = if k.has_local {
            (k.b_start, k.b_end)
        } else {
            (g.blanks, g.blanks)
        };
        let implicit_skip = key_is_numeric(&f) || f.month;
        let line_offset = k.ef == 1 && k.ec != 0;
        if !zero_width
            && plan.sep.is_none()
            && !line_offset
            && ((!skips && !implicit_skip)
                || (!skips && k.sc > 1)
                || (!skipe && k.ec != 0))
        {
            puts(out, "sort: leading blanks are significant in key ");
            write_uint(out, keynum);
            puts(out, "; consider also specifying 'b'\n");
        }
        if key_is_numeric(&f) && (k.ef == 0 || k.sf < k.ef) {
            puts(out, "sort: key ");
            write_uint(out, keynum);
            puts(out, " is numeric and spans multiple fields\n");
        }
        let key_ignore = if f.dict {
            1u8
        } else if f.nonprint {
            2u8
        } else {
            0u8
        };
        let ug_ignore = if ug_dict {
            1u8
        } else if ug_nonprint {
            2u8
        } else {
            0u8
        };
        if ug_ignore != 0 && ug_ignore == key_ignore {
            ug_dict = false;
            ug_nonprint = false;
        }
        if ug_fold && f.fold {
            ug_fold = false;
        }
        if skips {
            ug_skips = false;
        }
        if skipe {
            ug_skipe = false;
        }
        if f.month {
            ug_month = false;
        }
        if f.numeric {
            ug_num = false;
        }
        if f.general {
            ug_gen = false;
        }
        if f.human {
            ug_hum = false;
        }
        if f.random {
            ug_rand = false;
        }
        if f.version_sort {
            ug_ver = false;
        }
        if f.reverse {
            ug_rev = false;
        }
        keynum += 1;
        ki += 1;
    }
    let ug_order = ug_skips
        || ug_skipe
        || ug_dict
        || ug_nonprint
        || ug_fold
        || ug_gen
        || ug_hum
        || ug_month
        || ug_num
        || ug_rand
        || ug_ver;
    let su = plan.stable || plan.unique;
    if ug_order || (ug_rev && su) {
        let mut opts = [0u8; 12];
        let mut n = 0usize;
        if ug_skips || ug_skipe {
            opts[n] = b'b';
            n += 1;
        }
        if ug_dict {
            opts[n] = b'd';
            n += 1;
        }
        if ug_fold {
            opts[n] = b'f';
            n += 1;
        }
        if ug_gen {
            opts[n] = b'g';
            n += 1;
        }
        if ug_hum {
            opts[n] = b'h';
            n += 1;
        }
        if ug_nonprint {
            opts[n] = b'i';
            n += 1;
        }
        if ug_month {
            opts[n] = b'M';
            n += 1;
        }
        if ug_num {
            opts[n] = b'n';
            n += 1;
        }
        if ug_rand {
            opts[n] = b'R';
            n += 1;
        }
        if ug_rev && su {
            opts[n] = b'r';
            n += 1;
        }
        if ug_ver {
            opts[n] = b'V';
            n += 1;
        }
        if n == 1 {
            puts(out, "sort: option '-");
        } else {
            puts(out, "sort: options '-");
        }
        putb(out, &opts[..n]);
        if n == 1 {
            puts(out, "' is ignored\n");
        } else {
            puts(out, "' are ignored\n");
        }
    }
    if ug_rev && !su {
        puts(out, "sort: option '-r' only applies to last-resort comparison\n");
    }
}

fn write_debug_line(line: &[u8], plan: &Plan, out: &mut dyn Sink) {
    for &b in line {
        putb(out, &[if b == b'\t' { b'>' } else { b }]);
    }
    putb(out, &[b'\n']);
    if plan.nkeys == 0 {
        if !default_key_compare_flags(&plan.global) {
            let k = KeySpec::default_key();
            let f = plan.global;
            debug_underline(line, Some(&k), &f, f.blanks, f.blanks, plan.sep, out);
            if !plan.unique && !plan.stable {
                debug_underline(line, None, &f, false, false, plan.sep, out);
            }
        } else {
            debug_underline(line, None, &plan.global, false, false, plan.sep, out);
        }
    } else {
        let mut ki = 0usize;
        while ki < plan.nkeys {
            let k = plan.keys[ki];
            let f = plan.effective(&k);
            let (skips, skipe) = if k.has_local {
                (k.b_start, k.b_end)
            } else {
                (plan.global.blanks, plan.global.blanks)
            };
            debug_underline(line, Some(&k), &f, skips, skipe, plan.sep, out);
            ki += 1;
        }
        if !plan.unique && !plan.stable {
            debug_underline(line, None, &plan.global, false, false, plan.sep, out);
        }
    }
}

fn write_sorted(n: usize, plan: &Plan, delim: u8, out: &mut dyn Sink) -> i32 {
    let mut prev: Option<usize> = None;
    for pos in 0..n {
        let idx = order_get(pos) as usize;
        if plan.unique {
            if let Some(p) = prev {
                if cmp_keys_bytes(line_slice(p), line_slice(idx), plan) == 0 {
                    continue;
                }
            }
            prev = Some(idx);
        }
        if plan.debug {
            write_debug_line(line_slice(idx), plan, out);
        } else {
            write_delim(out, line_slice(idx), delim);
        }
    }
    0
}

fn run_check(n: usize, plan: &Plan, out: &mut dyn Sink) -> i32 {
    let mut i = 1usize;
    while i < n {
        let a = line_slice(i - 1);
        let b = line_slice(i);
        let mut c = cmp_keys_bytes(a, b, plan);
        if c == 0 && !plan.stable && !plan.unique {
            /* Like GNU sort, check mode applies the last-resort whole-line
             * comparison unless --stable or -u suppresses it; with -u equal
             * keys are themselves a disorder (compare() returns 0 early). */
            c = cmp_raw(a, b);
            if plan.global.reverse {
                c = -c;
            }
        }
        let disorder = c > 0 || (plan.unique && c == 0);
        if disorder {
            if !plan.silent_check {
                let r = line_rec(i);
                puts(out, "sort: ");
                putb(out, label_bytes(r.src as usize));
                puts(out, ":");
                write_uint(out, r.ln);
                puts(out, ": disorder: ");
                putb(out, b);
                puts(out, "\n");
            }
            return 1;
        }
        i += 1;
    }
    0
}

fn write_file_output(path: &[u8], n: usize, plan: &Plan, delim: u8,
                     shell: &mut Shell, out: &mut dyn Sink) -> i32 {
    let mut abs = [0u8; PATH_MAX];
    let an = shell.abs_path(path, &mut abs);
    if an == 0 {
        puts(out, "sort: open failed: ");
        putb(out, path);
        puts(out, ": Invalid argument\n");
        return 2;
    }
    let ap = to_str(&abs[..an]);
    let flags = fs::O_WRONLY | fs::O_CREAT | fs::O_TRUNC;
    let fd = match fs::openat(fs::AT_FDCWD, ap, flags) {
        Ok(f) => f,
        Err(_) => {
            puts(out, "sort: open failed: ");
            putb(out, path);
            puts(out, ": No such file or directory\n");
            return 2;
        }
    };
    let mut sink = super::FileSink::new(fd);
    write_sorted(n, plan, delim, &mut sink);
    let ok = sink.ok();
    fs::close(fd);
    if !ok {
        puts(out, "sort: write failed: ");
        putb(out, path);
        puts(out, ": Input/output error\n");
        return 2;
    }
    0
}

fn feed_files0(
    chunk: &[u8],
    tok: &mut [u8; PATH_MAX],
    tlen: &mut usize,
    arena: &mut usize,
    count: &mut usize,
    out: &mut dyn Sink,
) -> bool {
    for &b in chunk {
        if b == 0 {
            if !store_label(arena, *count, &tok[..*tlen]) {
                puts(out, "sort: too many input file names\n");
                return false;
            }
            *count += 1;
            *tlen = 0;
        } else {
            if *tlen >= PATH_MAX {
                puts(out, "sort: file name too long\n");
                return false;
            }
            tok[*tlen] = b;
            *tlen += 1;
        }
    }
    true
}

fn read_files0(
    shell: &mut Shell,
    src: &[u8],
    stdin: &mut Stdin,
    arena: &mut usize,
    out: &mut dyn Sink,
) -> Option<usize> {
    let mut tok = [0u8; PATH_MAX];
    let mut tlen = 0usize;
    let mut count = 0usize;
    let mut buf = [0u8; fs::IO_MAX];
    if src == b"-" {
        loop {
            let n = stdin.read(&mut buf);
            if n == 0 {
                break;
            }
            if !feed_files0(&buf[..n], &mut tok, &mut tlen, arena, &mut count, out) {
                return None;
            }
        }
    } else {
        if src.is_empty() {
            puts(out, "sort: open failed: '': No such file or directory\n");
            return None;
        }
        let mut abs = [0u8; PATH_MAX];
        let n = shell.abs_path(src, &mut abs);
        if n == 0 {
            puts(out, "sort: open failed: ");
            putb(out, src);
            puts(out, ": Invalid argument\n");
            return None;
        }
        let ap = to_str(&abs[..n]);
        match fs::stat(ap) {
            None => {
                puts(out, "sort: open failed: ");
                putb(out, src);
                puts(out, ": No such file or directory\n");
                return None;
            }
            Some(st) if st.mode == fs::MODE_DIR => {
                puts(out, "sort: cannot read file names from '");
                putb(out, src);
                puts(out, "'\n");
                return None;
            }
            Some(_) => {}
        }
        let fd = match fs::open(ap, false) {
            Some(f) => f,
            None => {
                puts(out, "sort: open failed: ");
                putb(out, src);
                puts(out, ": Permission denied\n");
                return None;
            }
        };
        loop {
            let r = fs::read(fd, &mut buf);
            if r < 0 {
                fs::close(fd);
                puts(out, "sort: cannot read file names from '");
                putb(out, src);
                puts(out, "'\n");
                return None;
            }
            if r == 0 {
                break;
            }
            if !feed_files0(&buf[..r as usize], &mut tok, &mut tlen, arena, &mut count, out) {
                fs::close(fd);
                return None;
            }
        }
        fs::close(fd);
    }
    if tlen > 0 {
        if !store_label(arena, count, &tok[..tlen]) {
            puts(out, "sort: too many input file names\n");
            return None;
        }
        count += 1;
    }
    if count == 0 {
        puts(out, "sort: no input from '");
        putb(out, src);
        puts(out, "'\n");
        return None;
    }
    let mut i = 0usize;
    while i < count {
        let name = label_bytes(i);
        if name == b"-" {
            puts(out, "sort: when reading file names from stdin, no file name of '-' allowed\n");
            return None;
        }
        if name.is_empty() {
            puts(out, "sort: ");
            putb(out, src);
            puts(out, ":");
            write_uint(out, (i + 1) as u32);
            puts(out, ": invalid zero-length file name\n");
            return None;
        }
        i += 1;
    }
    Some(count)
}

struct SeedCounter(UnsafeCell<u64>);
unsafe impl Sync for SeedCounter {}
static SEED_COUNTER: SeedCounter = SeedCounter(UnsafeCell::new(0));

fn fallback_seed() -> [u8; 16] {
    let ctr = unsafe {
        let p = SEED_COUNTER.0.get();
        *p = (*p).wrapping_add(1);
        *p
    };
    let mut material = [0u8; 32];
    if let Some(t) = crate::sys::localtime() {
        material[0] = t.year as u8;
        material[1] = (t.year >> 8) as u8;
        material[2] = t.month;
        material[3] = t.day;
        material[4] = t.hour;
        material[5] = t.minute;
        material[6] = t.second;
        material[7] = t.weekday;
    }
    let pid = crate::sys::getpid();
    material[8..16].copy_from_slice(&pid.to_le_bytes());
    material[16..24].copy_from_slice(&ctr.to_le_bytes());
    let mut h = Md5::new();
    h.update(&material);
    h.finish()
}

fn plan_needs_random(plan: &Plan) -> bool {
    if plan.global.random {
        return true;
    }
    let mut i = 0usize;
    while i < plan.nkeys {
        if plan.effective(&plan.keys[i]).random {
            return true;
        }
        i += 1;
    }
    false
}

fn load_random_seed(shell: &mut Shell, plan: &Plan, out: &mut dyn Sink) -> Option<[u8; 16]> {
    let src = match plan.random_source {
        Some(s) => s,
        None => return Some(fallback_seed()),
    };
    if src.is_empty() {
        puts(out, "sort: open failed: '': No such file or directory\n");
        return None;
    }
    let mut abs = [0u8; PATH_MAX];
    let n = shell.abs_path(src, &mut abs);
    if n == 0 {
        puts(out, "sort: open failed: ");
        putb(out, src);
        puts(out, ": Invalid argument\n");
        return None;
    }
    let ap = to_str(&abs[..n]);
    match fs::stat(ap) {
        None => {
            puts(out, "sort: open failed: ");
            putb(out, src);
            puts(out, ": No such file or directory\n");
            return None;
        }
        Some(st) if st.mode == fs::MODE_DIR => {
            puts(out, "sort: '");
            putb(out, src);
            puts(out, "': read error: Is a directory\n");
            return None;
        }
        Some(_) => {}
    }
    let fd = match fs::open(ap, false) {
        Some(f) => f,
        None => {
            puts(out, "sort: open failed: ");
            putb(out, src);
            puts(out, ": Permission denied\n");
            return None;
        }
    };
    let mut seed = [0u8; 16];
    let mut got = 0usize;
    while got < 16 {
        let r = fs::read(fd, &mut seed[got..]);
        if r < 0 {
            fs::close(fd);
            puts(out, "sort: '");
            putb(out, src);
            puts(out, "': read error: Input/output error\n");
            return None;
        }
        if r == 0 {
            break;
        }
        got += r as usize;
    }
    fs::close(fd);
    if got < 16 {
        puts(out, "sort: '");
        putb(out, src);
        puts(out, "': end of file\n");
        return None;
    }
    Some(seed)
}

pub(super) fn cmd_sort(
    shell: &mut Shell,
    cmd: &Cmd,
    stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    let mut plan = match parse_opts(cmd, out) {
        Ok(p) => p,
        Err(rc) => return rc,
    };
    if plan.help {
        out.write(SORT_HELP);
        return 0;
    }
    if plan.version {
        puts(out, "sort (Novus OS nsh) 1.0\n");
        return 0;
    }
    let delim = if plan.zero { 0u8 } else { b'\n' };
    if plan.files0.is_some() && plan.nops > 0 {
        puts(out, "sort: extra operand '");
        putb(out, cmd.argv[plan.ops[0]]);
        puts(out, "'\nfile operands cannot be combined with --files0-from\n");
        try_help(out);
        return 2;
    }
    if !check_ordering_compat(&plan, out) {
        return 2;
    }
    if plan.debug {
        if plan.check || plan.output.is_some() {
            puts(out, "sort: options '-");
            if plan.check {
                putb(out, &[if plan.silent_check { b'C' } else { b'c' }]);
            } else {
                putb(out, &[b'o']);
            }
            puts(out, " --debug' are incompatible\n");
            return 2;
        }
        puts(out, "sort: text ordering performed using simple byte comparison\n");
        debug_warnings(&plan, out);
    }
    if plan_needs_random(&plan) {
        plan.random_seed = match load_random_seed(shell, &plan, out) {
            Some(seed) => seed,
            None => return 2,
        };
    }
    let mut arena = 0usize;
    let mut nsources = 0usize;
    let mut loader = Loader::new();
    let mut io_err = false;

    if let Some(src) = plan.files0 {
        nsources = match read_files0(shell, src, stdin, &mut arena, out) {
            Some(c) => c,
            None => return 2,
        };
        let mut k = 0usize;
        while k < nsources {
            let name = label_bytes(k);
            if !load_file(shell, name, &mut loader, delim, k as u16, out) {
                io_err = true;
                break;
            }
            k += 1;
        }
    } else if plan.nops == 0 {
        if !store_label(&mut arena, 0, b"-") {
            puts(out, "sort: too many input file names\n");
            return 2;
        }
        nsources = 1;
        load_stdin(&mut loader, stdin, delim, 0);
    } else {
        let mut k = 0usize;
        while k < plan.nops {
            let name = cmd.argv[plan.ops[k]];
            if !store_label(&mut arena, k, name) {
                puts(out, "sort: too many input file names\n");
                return 2;
            }
            if name == b"-" {
                load_stdin(&mut loader, stdin, delim, k as u16);
            } else if !load_file(shell, name, &mut loader, delim, k as u16, out) {
                io_err = true;
                break;
            }
            nsources += 1;
            k += 1;
        }
    }
    if io_err {
        return 2;
    }
    if loader.overflow {
        puts(out, "sort: input too large (limit 262144 bytes or 8192 lines)\n");
        return 1;
    }
    let n = loader.n;

    if plan.check {
        return run_check(n, &plan, out);
    }
    if plan.merge {
        merge_indices(n, nsources, &plan);
    } else {
        sort_indices(n, &plan);
    }
    if let Some(path) = plan.output {
        return write_file_output(path, n, &plan, delim, shell, out);
    }
    write_sorted(n, &plan, delim, out);
    0
}
