//! `dircolors`: output commands to set the `LS_COLORS` environment variable.
//!
//! Matches GNU coreutils 8.32 dircolors: Bourne/C-shell output, the embedded
//! default database (`--print-database`), TERM fnmatch gating, extension and
//! file-type keywords, quoting, diagnostics and exit status. All working
//! buffers are fixed-size stack storage (no heap).

use super::{to_str, Cmd, Sink, Shell, Stdin, MAX_ARGS, PATH_MAX};
use crate::fs;

const HELP: &str = "Usage: dircolors [OPTION]... [FILE]\nOutput commands to set the LS_COLORS environment variable.\n\nDetermine format of output:\n  -b, --sh, --bourne-shell    output Bourne shell code to set LS_COLORS\n  -c, --csh, --c-shell        output C shell code to set LS_COLORS\n  -p, --print-database        output defaults\n      --help     display this help and exit\n      --version  output version information and exit\n\nIf FILE is specified, read it to determine which colors to use for which\nfile types and extensions.  Otherwise, a precompiled database is used.\nFor details on the format of these files, run 'dircolors --print-database'.\n\nGNU coreutils online help: <https://www.gnu.org/software/coreutils/>\nReport any translation bugs to <https://translationproject.org/team/>\nFull documentation <https://www.gnu.org/software/coreutils/dircolors>\nor available locally via: info '(coreutils) dircolors invocation'\n";

const VERSION: &str = "dircolors (Novus OS nsh) 1.0\n";

const DB: &str = "# Configuration file for dircolors, a utility to help you set the\n# LS_COLORS environment variable used by GNU ls with the --color option.\n# Copyright (C) 1996-2020 Free Software Foundation, Inc.\n# Copying and distribution of this file, with or without modification,\n# are permitted provided the copyright notice and this notice are preserved.\n# The keywords COLOR, OPTIONS, and EIGHTBIT (honored by the\n# slackware version of dircolors) are recognized but ignored.\n# Below are TERM entries, which can be a glob patterns, to match\n# against the TERM environment variable to determine if it is colorizable.\nTERM Eterm\nTERM ansi\nTERM *color*\nTERM con[0-9]*x[0-9]*\nTERM cons25\nTERM console\nTERM cygwin\nTERM dtterm\nTERM gnome\nTERM hurd\nTERM jfbterm\nTERM konsole\nTERM kterm\nTERM linux\nTERM linux-c\nTERM mlterm\nTERM putty\nTERM rxvt*\nTERM screen*\nTERM st\nTERM terminator\nTERM tmux*\nTERM vt100\nTERM xterm*\n# Below are the color init strings for the basic file types.\n# One can use codes for 256 or more colors supported by modern terminals.\n# The default color codes use the capabilities of an 8 color terminal\n# with some additional attributes as per the following codes:\n# Attribute codes:\n# 00=none 01=bold 04=underscore 05=blink 07=reverse 08=concealed\n# Text color codes:\n# 30=black 31=red 32=green 33=yellow 34=blue 35=magenta 36=cyan 37=white\n# Background color codes:\n# 40=black 41=red 42=green 43=yellow 44=blue 45=magenta 46=cyan 47=white\n#NORMAL 00 # no color code at all\n#FILE 00 # regular file: use no color at all\nRESET 0 # reset to \"normal\" color\nDIR 01;34 # directory\nLINK 01;36 # symbolic link. (If you set this to 'target' instead of a\n # numerical value, the color is as for the file pointed to.)\nMULTIHARDLINK 00 # regular file with more than one link\nFIFO 40;33 # pipe\nSOCK 01;35 # socket\nDOOR 01;35 # door\nBLK 40;33;01 # block device driver\nCHR 40;33;01 # character device driver\nORPHAN 40;31;01 # symlink to nonexistent file, or non-stat'able file ...\nMISSING 00 # ... and the files they point to\nSETUID 37;41 # file that is setuid (u+s)\nSETGID 30;43 # file that is setgid (g+s)\nCAPABILITY 30;41 # file with capability\nSTICKY_OTHER_WRITABLE 30;42 # dir that is sticky and other-writable (+t,o+w)\nOTHER_WRITABLE 34;42 # dir that is other-writable (o+w) and not sticky\nSTICKY 37;44 # dir with the sticky bit set (+t) and not other-writable\n# This is for files with execute permission:\nEXEC 01;32\n# List any file extensions like '.gz' or '.tar' that you would like ls\n# to colorize below. Put the extension, a space, and the color init string.\n# (and any comments you want to add after a '#')\n# If you use DOS-style suffixes, you may want to uncomment the following:\n#.cmd 01;32 # executables (bright green)\n#.exe 01;32\n#.com 01;32\n#.btm 01;32\n#.bat 01;32\n# Or if you want to colorize scripts even if they do not have the\n# executable bit actually set.\n#.sh 01;32\n#.csh 01;32\n # archives or compressed (bright red)\n.tar 01;31\n.tgz 01;31\n.arc 01;31\n.arj 01;31\n.taz 01;31\n.lha 01;31\n.lz4 01;31\n.lzh 01;31\n.lzma 01;31\n.tlz 01;31\n.txz 01;31\n.tzo 01;31\n.t7z 01;31\n.zip 01;31\n.z 01;31\n.dz 01;31\n.gz 01;31\n.lrz 01;31\n.lz 01;31\n.lzo 01;31\n.xz 01;31\n.zst 01;31\n.tzst 01;31\n.bz2 01;31\n.bz 01;31\n.tbz 01;31\n.tbz2 01;31\n.tz 01;31\n.deb 01;31\n.rpm 01;31\n.jar 01;31\n.war 01;31\n.ear 01;31\n.sar 01;31\n.rar 01;31\n.alz 01;31\n.ace 01;31\n.zoo 01;31\n.cpio 01;31\n.7z 01;31\n.rz 01;31\n.cab 01;31\n.wim 01;31\n.swm 01;31\n.dwm 01;31\n.esd 01;31\n# image formats\n.jpg 01;35\n.jpeg 01;35\n.mjpg 01;35\n.mjpeg 01;35\n.gif 01;35\n.bmp 01;35\n.pbm 01;35\n.pgm 01;35\n.ppm 01;35\n.tga 01;35\n.xbm 01;35\n.xpm 01;35\n.tif 01;35\n.tiff 01;35\n.png 01;35\n.svg 01;35\n.svgz 01;35\n.mng 01;35\n.pcx 01;35\n.mov 01;35\n.mpg 01;35\n.mpeg 01;35\n.m2v 01;35\n.mkv 01;35\n.webm 01;35\n.webp 01;35\n.ogm 01;35\n.mp4 01;35\n.m4v 01;35\n.mp4v 01;35\n.vob 01;35\n.qt 01;35\n.nuv 01;35\n.wmv 01;35\n.asf 01;35\n.rm 01;35\n.rmvb 01;35\n.flc 01;35\n.avi 01;35\n.fli 01;35\n.flv 01;35\n.gl 01;35\n.dl 01;35\n.xcf 01;35\n.xwd 01;35\n.yuv 01;35\n.cgm 01;35\n.emf 01;35\n# https://wiki.xiph.org/MIME_Types_and_File_Extensions\n.ogv 01;35\n.ogx 01;35\n# audio formats\n.aac 00;36\n.au 00;36\n.flac 00;36\n.m4a 00;36\n.mid 00;36\n.midi 00;36\n.mka 00;36\n.mp3 00;36\n.mpc 00;36\n.ogg 00;36\n.ra 00;36\n.wav 00;36\n# https://wiki.xiph.org/MIME_Types_and_File_Extensions\n.oga 00;36\n.opus 00;36\n.spx 00;36\n.xspf 00;36\n";

const TRY: &str = "Try 'dircolors --help' for more information.\n";

// GNU dircolors' precompiled database does not fit in a single input line;
// these caps match the largest buffers used elsewhere in the shell.
const OUT_CAP: usize = 8192;
const LINE_CAP: usize = 4096;
const READ_CAP: usize = 1024;

const SYNTAX_UNKNOWN: u8 = 0;
const SYNTAX_BOURNE: u8 = 1;
const SYNTAX_C: u8 = 2;

// Parser states from dircolors.c.
const ST_TERMNO: u8 = 0;
const ST_TERMYES: u8 = 1;
const ST_TERMSURE: u8 = 2;
const ST_GLOBAL: u8 = 3;

// (keyword, LS_COLORS key) in the exact lookup order used by GNU dircolors.
const SLACK_CODES: [(&str, &str); 37] = [
    ("NORMAL", "no"),
    ("NORM", "no"),
    ("FILE", "fi"),
    ("RESET", "rs"),
    ("DIR", "di"),
    ("LNK", "ln"),
    ("LINK", "ln"),
    ("SYMLINK", "ln"),
    ("ORPHAN", "or"),
    ("MISSING", "mi"),
    ("FIFO", "pi"),
    ("PIPE", "pi"),
    ("SOCK", "so"),
    ("BLK", "bd"),
    ("BLOCK", "bd"),
    ("CHR", "cd"),
    ("CHAR", "cd"),
    ("DOOR", "do"),
    ("EXEC", "ex"),
    ("LEFT", "lc"),
    ("LEFTCODE", "lc"),
    ("RIGHT", "rc"),
    ("RIGHTCODE", "rc"),
    ("END", "ec"),
    ("ENDCODE", "ec"),
    ("SUID", "su"),
    ("SETUID", "su"),
    ("SGID", "sg"),
    ("SETGID", "sg"),
    ("STICKY", "st"),
    ("OTHER_WRITABLE", "ow"),
    ("OWR", "ow"),
    ("STICKY_OTHER_WRITABLE", "tw"),
    ("OWT", "tw"),
    ("CAPABILITY", "ca"),
    ("MULTIHARDLINK", "mh"),
    ("CLRTOEOL", "cl"),
];

// Long options in declaration order: (name, option id).
const LONG_OPTS: [(&[u8], u8); 7] = [
    (b"bourne-shell", b'b'),
    (b"sh", b'b'),
    (b"csh", b'c'),
    (b"c-shell", b'c'),
    (b"print-database", b'p'),
    (b"help", b'H'),
    (b"version", b'V'),
];

fn puts(out: &mut dyn Sink, s: &str) {
    out.write(s.as_bytes());
}

fn putb(out: &mut dyn Sink, b: &[u8]) {
    out.write(b);
}

fn usage_error(out: &mut dyn Sink, msg: &[u8], with_try: bool) -> i32 {
    puts(out, "dircolors: ");
    putb(out, msg);
    puts(out, "\n");
    if with_try {
        puts(out, TRY);
    }
    1
}

fn is_space(b: u8) -> bool {
    b == b' ' || (0x09..=0x0d).contains(&b)
}

fn eq_ascii_icase(a: &[u8], b: &[u8]) -> bool {
    if a.len() != b.len() {
        return false;
    }
    let mut i = 0;
    while i < a.len() {
        let x = a[i];
        let y = b[i];
        let lx = if x.is_ascii_uppercase() { x + 32 } else { x };
        let ly = if y.is_ascii_uppercase() { y + 32 } else { y };
        if lx != ly {
            return false;
        }
        i += 1;
    }
    true
}

// fnmatch(pattern, string, 0) for the C locale. Covers the constructs used by
// TERM entries (literals, *, ?, [...] with ranges, negation and backslash).
fn fnmatch(pat: &[u8], text: &[u8]) -> bool {
    fmatch(pat, text)
}

fn fmatch(pat: &[u8], text: &[u8]) -> bool {
    if pat.is_empty() {
        return text.is_empty();
    }
    match pat[0] {
        b'*' => {
            let mut k = 1usize;
            while k < pat.len() && pat[k] == b'*' {
                k += 1;
            }
            if fmatch(&pat[k..], text) {
                return true;
            }
            let mut i = 0usize;
            while i < text.len() {
                if fmatch(&pat[k..], &text[i + 1..]) {
                    return true;
                }
                i += 1;
            }
            false
        }
        b'?' => !text.is_empty() && fmatch(&pat[1..], &text[1..]),
        b'[' => {
            if text.is_empty() {
                return false;
            }
            match match_bracket(pat, text[0]) {
                Some((matched, used)) => matched && fmatch(&pat[used..], &text[1..]),
                None => text[0] == b'[' && fmatch(&pat[1..], &text[1..]),
            }
        }
        b'\\' => {
            if pat.len() >= 2 {
                !text.is_empty() && text[0] == pat[1] && fmatch(&pat[2..], &text[1..])
            } else {
                !text.is_empty() && text[0] == b'\\' && fmatch(&pat[1..], &text[1..])
            }
        }
        c => !text.is_empty() && text[0] == c && fmatch(&pat[1..], &text[1..]),
    }
}

// Returns (matched, bytes consumed including closing ']').
fn match_bracket(pat: &[u8], ch: u8) -> Option<(bool, usize)> {
    let mut i = 1usize;
    let mut neg = false;
    if i < pat.len() && (pat[i] == b'!' || pat[i] == b'^') {
        neg = true;
        i += 1;
    }
    let mut matched = false;
    let mut first = true;
    while i < pat.len() {
        if pat[i] == b']' && !first {
            let res = if neg { !matched } else { matched };
            return Some((res, i + 1));
        }
        first = false;
        let mut c = pat[i];
        let escaped = c == b'\\' && i + 1 < pat.len();
        if escaped {
            i += 1;
            c = pat[i];
        }
        if !escaped
            && i + 2 < pat.len()
            && pat[i + 1] == b'-'
            && pat[i + 2] != b']'
        {
            let lo = c;
            let mut hi = pat[i + 2];
            let mut step = 3usize;
            if hi == b'\\' && i + 3 < pat.len() {
                hi = pat[i + 3];
                step = 4;
            }
            if lo <= ch && ch <= hi {
                matched = true;
            }
            i += step;
        } else {
            if c == ch {
                matched = true;
            }
            i += 1;
        }
    }
    None
}

struct Buf {
    b: [u8; OUT_CAP],
    n: usize,
    overflow: bool,
}

impl Buf {
    fn new() -> Buf {
        Buf { b: [0u8; OUT_CAP], n: 0, overflow: false }
    }

    fn push(&mut self, c: u8) {
        if self.n < OUT_CAP {
            self.b[self.n] = c;
            self.n += 1;
        } else {
            self.overflow = true;
        }
    }

    fn quoted(&mut self, s: &[u8]) {
        let mut need_backslash = true;
        let mut i = 0usize;
        while i < s.len() {
            let c = s[i];
            match c {
                b'\'' => {
                    self.push(b'\'');
                    self.push(b'\\');
                    self.push(b'\'');
                    need_backslash = true;
                }
                b'\\' | b'^' => {
                    need_backslash = !need_backslash;
                }
                b':' | b'=' => {
                    if need_backslash {
                        self.push(b'\\');
                    }
                    need_backslash = true;
                }
                _ => {
                    need_backslash = true;
                }
            }
            self.push(c);
            i += 1;
        }
    }

    fn emit_pattern(&mut self, kw: &[u8], arg: &[u8], add_star: bool) {
        if add_star {
            self.push(b'*');
        }
        self.quoted(kw);
        self.push(b'=');
        self.quoted(arg);
        self.push(b':');
    }

    fn emit_code(&mut self, code: &[u8], arg: &[u8]) {
        self.push(code[0]);
        self.push(code[1]);
        self.push(b'=');
        self.quoted(arg);
        self.push(b':');
    }
}

fn parse_line(line: &[u8]) -> (Option<&[u8]>, Option<&[u8]>) {
    let mut p = 0usize;
    while p < line.len() && is_space(line[p]) {
        p += 1;
    }
    if p >= line.len() || line[p] == b'#' {
        return (None, None);
    }
    let ks = p;
    while p < line.len() && !is_space(line[p]) {
        p += 1;
    }
    let kw = &line[ks..p];
    if p >= line.len() {
        return (Some(kw), None);
    }
    loop {
        p += 1;
        if p >= line.len() {
            return (Some(kw), None);
        }
        if !is_space(line[p]) {
            break;
        }
    }
    if line[p] == b'#' {
        return (Some(kw), None);
    }
    let as_ = p;
    while p < line.len() && line[p] != b'#' {
        p += 1;
    }
    let mut ae = p;
    while ae > as_ && is_space(line[ae - 1]) {
        ae -= 1;
    }
    (Some(kw), Some(&line[as_..ae]))
}

fn write_num(out: &mut dyn Sink, mut n: usize) {
    let mut d = [0u8; 24];
    let mut i = 24usize;
    if n == 0 {
        out.write(b"0");
        return;
    }
    while n > 0 {
        i -= 1;
        d[i] = b'0' + (n % 10) as u8;
        n /= 10;
    }
    out.write(&d[i..]);
}

fn diag_prefix(out: &mut dyn Sink, display: &[u8], line_no: usize, what: &str) {
    puts(out, "dircolors: ");
    putb(out, display);
    puts(out, ":");
    write_num(out, line_no);
    puts(out, ": ");
    puts(out, what);
}

fn process_line(
    line: &[u8],
    line_no: usize,
    display: &[u8],
    term: &[u8],
    state: &mut u8,
    acc: &mut Buf,
    out: &mut dyn Sink,
    ok: &mut bool,
) {
    let (kwo, argo) = parse_line(line);
    let kw = match kwo {
        Some(k) => k,
        None => return,
    };
    let arg = match argo {
        Some(a) => a,
        None => {
            diag_prefix(out, display, line_no, "invalid line;  missing second token\n");
            *ok = false;
            return;
        }
    };
    let mut unrecognized = false;
    if eq_ascii_icase(kw, b"TERM") {
        if fnmatch(arg, term) {
            *state = ST_TERMSURE;
        } else if *state != ST_TERMSURE {
            *state = ST_TERMNO;
        }
    } else {
        if *state == ST_TERMSURE {
            *state = ST_TERMYES;
        }
        if *state != ST_TERMNO {
            if !kw.is_empty() && kw[0] == b'.' {
                acc.emit_pattern(kw, arg, true);
            } else if !kw.is_empty() && kw[0] == b'*' {
                acc.emit_pattern(kw, arg, false);
            } else if eq_ascii_icase(kw, b"OPTIONS")
                || eq_ascii_icase(kw, b"COLOR")
                || eq_ascii_icase(kw, b"EIGHTBIT")
            {
                // Recognized but ignored, matching GNU dircolors.
            } else {
                let mut found: Option<&str> = None;
                let mut i = 0usize;
                while i < SLACK_CODES.len() {
                    if eq_ascii_icase(kw, SLACK_CODES[i].0.as_bytes()) {
                        found = Some(SLACK_CODES[i].1);
                        break;
                    }
                    i += 1;
                }
                match found {
                    Some(code) => acc.emit_code(code.as_bytes(), arg),
                    None => unrecognized = true,
                }
            }
        } else {
            unrecognized = true;
        }
    }
    if unrecognized && (*state == ST_TERMSURE || *state == ST_TERMYES) {
        diag_prefix(out, display, line_no, "unrecognized keyword ");
        putb(out, kw);
        puts(out, "\n");
        *ok = false;
    }
}

struct ByteReader {
    fd: u64,
    is_stdin: bool,
    buf: [u8; READ_CAP],
    pos: usize,
    len: usize,
    eof: bool,
}

impl ByteReader {
    fn new(fd: u64, is_stdin: bool) -> ByteReader {
        ByteReader { fd, is_stdin, buf: [0u8; READ_CAP], pos: 0, len: 0, eof: false }
    }

    fn next(&mut self, stdin: &mut Stdin) -> Option<u8> {
        if self.pos >= self.len {
            if self.eof {
                return None;
            }
            let n = if self.is_stdin {
                stdin.read(&mut self.buf)
            } else {
                let r = fs::read(self.fd, &mut self.buf);
                if r < 0 { 0 } else { r as usize }
            };
            self.pos = 0;
            self.len = n;
            if n == 0 {
                self.eof = true;
                return None;
            }
        }
        let c = self.buf[self.pos];
        self.pos += 1;
        Some(c)
    }

    fn read_line(&mut self, line: &mut [u8; LINE_CAP], stdin: &mut Stdin) -> Option<usize> {
        let mut n = 0usize;
        let mut any = false;
        loop {
            match self.next(stdin) {
                None => {
                    if !any {
                        return None;
                    }
                    return Some(n);
                }
                Some(c) => {
                    any = true;
                    if c == b'\n' {
                        return Some(n);
                    }
                    if n < LINE_CAP {
                        line[n] = c;
                        n += 1;
                    }
                }
            }
        }
    }
}

fn parse_reader(
    rd: &mut ByteReader,
    display: &[u8],
    term: &[u8],
    stdin: &mut Stdin,
    acc: &mut Buf,
    out: &mut dyn Sink,
) -> bool {
    let mut state = ST_GLOBAL;
    let mut ok = true;
    let mut line = [0u8; LINE_CAP];
    let mut line_no = 0usize;
    loop {
        let n = match rd.read_line(&mut line, stdin) {
            Some(n) => n,
            None => break,
        };
        line_no += 1;
        let mut usable = n;
        let mut i = 0usize;
        while i < n {
            if line[i] == 0 {
                usable = i;
                break;
            }
            i += 1;
        }
        process_line(&line[..usable], line_no, display, term, &mut state, acc, out, &mut ok);
    }
    ok
}

fn parse_internal(term: &[u8], acc: &mut Buf, out: &mut dyn Sink) -> bool {
    let mut state = ST_GLOBAL;
    let mut ok = true;
    let bytes = DB.as_bytes();
    let mut start = 0usize;
    let mut line_no = 0usize;
    while start < bytes.len() {
        let mut end = start;
        while end < bytes.len() && bytes[end] != b'\n' {
            end += 1;
        }
        line_no += 1;
        process_line(&bytes[start..end], line_no, b"<internal>", term, &mut state, acc, out, &mut ok);
        start = if end < bytes.len() { end + 1 } else { end };
    }
    ok
}

fn parse_path(
    shell: &Shell,
    name: &[u8],
    term: &[u8],
    stdin: &mut Stdin,
    acc: &mut Buf,
    out: &mut dyn Sink,
) -> Option<bool> {
    let mut abs = [0u8; PATH_MAX];
    let n = shell.abs_path(name, &mut abs);
    if n == 0 {
        puts(out, "dircolors: ");
        putb(out, name);
        puts(out, ": No such file or directory\n");
        return None;
    }
    let ap = to_str(&abs[..n]);
    match fs::stat(ap) {
        None => {
            puts(out, "dircolors: ");
            putb(out, name);
            if fs::stat_code(ap) == fs::ERR_DENIED {
                puts(out, ": Permission denied\n");
            } else {
                puts(out, ": No such file or directory\n");
            }
            return None;
        }
        Some(st) if st.mode == fs::MODE_DIR => {
            // GNU dircolors opens a directory, getline fails and the empty
            // stream is treated as a valid configuration.
            return Some(true);
        }
        Some(_) => {}
    }
    match fs::open(ap, false) {
        None => {
            puts(out, "dircolors: ");
            putb(out, name);
            puts(out, ": Permission denied\n");
            None
        }
        Some(fd) => {
            let mut rd = ByteReader::new(fd, false);
            let ok = parse_reader(&mut rd, name, term, stdin, acc, out);
            fs::close(fd);
            Some(ok)
        }
    }
}

fn put_version(out: &mut dyn Sink) -> i32 {
    puts(out, VERSION);
    0
}

fn try_help(out: &mut dyn Sink) -> i32 {
    puts(out, TRY);
    1
}

pub(super) fn cmd_dircolors(
    shell: &mut Shell,
    cmd: &Cmd,
    stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    let mut syntax = SYNTAX_UNKNOWN;
    let mut print_database = false;
    let mut ops = [0usize; MAX_ARGS];
    let mut nops = 0usize;
    let mut opts_done = false;
    let mut i = 1usize;
    while i < cmd.argc {
        let a = cmd.argv[i];
        if !opts_done && a == b"--" {
            opts_done = true;
            i += 1;
            continue;
        }
        if !opts_done && a.len() > 2 && a[0] == b'-' && a[1] == b'-' {
            let body = &a[2..];
            let mut eq: Option<usize> = None;
            let mut q = 0usize;
            while q < body.len() {
                if body[q] == b'=' {
                    eq = Some(q);
                    break;
                }
                q += 1;
            }
            let key = match eq {
                Some(q) => &body[..q],
                None => body,
            };
            if key.is_empty() {
                // glibc getopt_long's ambiguity list for the empty prefix.
                puts(out, "dircolors: option '--=");
                if eq.is_some() {
                    putb(out, &body[1..]);
                }
                puts(
                    out,
                    "' is ambiguous; possibilities: '--bourne-shell' '--csh' '--c-shell' '--print-database' '--help' '--version'\n",
                );
                return try_help(out);
            }
            let mut count = 0usize;
            let mut only = 0usize;
            let mut differs = false;
            let mut j = 0usize;
            while j < LONG_OPTS.len() {
                let name = LONG_OPTS[j].0;
                if name.len() >= key.len() && &name[..key.len()] == key {
                    if count == 0 {
                        only = j;
                    } else {
                        if LONG_OPTS[j].1 != LONG_OPTS[only].1 {
                            differs = true;
                        }
                    }
                    count += 1;
                }
                j += 1;
            }
            if count == 0 {
                puts(out, "dircolors: unrecognized option '");
                putb(out, a);
                puts(out, "'\n");
                return try_help(out);
            }
            if differs {
                puts(out, "dircolors: option '--");
                putb(out, key);
                puts(out, "' is ambiguous; possibilities:");
                let mut k = 0usize;
                while k < LONG_OPTS.len() {
                    let name = LONG_OPTS[k].0;
                    if name.len() >= key.len() && &name[..key.len()] == key {
                        puts(out, " '--");
                        putb(out, name);
                        puts(out, "'");
                    }
                    k += 1;
                }
                puts(out, "\n");
                return try_help(out);
            }
            let opt = LONG_OPTS[only];
            if eq.is_some() {
                puts(out, "dircolors: option '--");
                putb(out, opt.0);
                puts(out, "' doesn't allow an argument\n");
                return try_help(out);
            }
            match opt.1 {
                b'b' => syntax = SYNTAX_BOURNE,
                b'c' => syntax = SYNTAX_C,
                b'p' => print_database = true,
                b'H' => {
                    puts(out, HELP);
                    return 0;
                }
                b'V' => return put_version(out),
                _ => {}
            }
            i += 1;
            continue;
        }
        if !opts_done && a.len() > 1 && a[0] == b'-' {
            let mut p = 1usize;
            while p < a.len() {
                match a[p] {
                    b'b' => syntax = SYNTAX_BOURNE,
                    b'c' => syntax = SYNTAX_C,
                    b'p' => print_database = true,
                    ch => {
                        puts(out, "dircolors: invalid option -- '");
                        out.write(&[ch]);
                        puts(out, "'\n");
                        return try_help(out);
                    }
                }
                p += 1;
            }
            i += 1;
            continue;
        }
        if nops < MAX_ARGS {
            ops[nops] = i;
            nops += 1;
        }
        i += 1;
    }

    if print_database && syntax != SYNTAX_UNKNOWN {
        puts(
            out,
            "dircolors: the options to output dircolors' internal database and\nto select a shell syntax are mutually exclusive\n",
        );
        return try_help(out);
    }
    let max_ops = if print_database { 0usize } else { 1usize };
    if nops > max_ops {
        let extra_idx = if print_database { 0usize } else { 1usize };
        puts(out, "dircolors: extra operand '");
        putb(out, cmd.argv[ops[extra_idx]]);
        puts(out, "'\n");
        if print_database {
            puts(out, "file operands cannot be combined with --print-database (-p)\n");
        }
        return try_help(out);
    }
    if print_database {
        puts(out, DB);
        return 0;
    }

    if syntax == SYNTAX_UNKNOWN {
        let shell_val = shell.get_var(b"SHELL");
        match shell_val {
            None => {
                puts(out, "dircolors: no SHELL environment variable, and no shell type option given\n");
                return 1;
            }
            Some(sv) if sv.is_empty() => {
                puts(out, "dircolors: no SHELL environment variable, and no shell type option given\n");
                return 1;
            }
            Some(sv) => {
                let mut base = sv;
                let mut k = 0usize;
                while k < sv.len() {
                    if sv[k] == b'/' {
                        base = &sv[k + 1..];
                    }
                    k += 1;
                }
                if base == b"csh" || base == b"tcsh" {
                    syntax = SYNTAX_C;
                } else {
                    syntax = SYNTAX_BOURNE;
                }
            }
        }
    }

    let term_owned = shell.get_var(b"TERM");
    let term: &[u8] = match term_owned {
        Some(t) if !t.is_empty() => t,
        _ => b"none",
    };
    let mut acc = Buf::new();
    let ok: bool;
    if nops == 1 {
        let name = cmd.argv[ops[0]];
        if name == b"-" {
            let mut rd = ByteReader::new(0, true);
            ok = parse_reader(&mut rd, b"-", term, stdin, &mut acc, out);
        } else {
            match parse_path(shell, name, term, stdin, &mut acc, out) {
                Some(v) => ok = v,
                None => return 1,
            }
        }
    } else {
        ok = parse_internal(term, &mut acc, out);
    }
    if !ok {
        return 1;
    }
    if acc.overflow {
        puts(out, "dircolors: LS_COLORS value too long\n");
        return 1;
    }
    if syntax == SYNTAX_BOURNE {
        puts(out, "LS_COLORS='");
        out.write(&acc.b[..acc.n]);
        puts(out, "';\nexport LS_COLORS\n");
    } else {
        puts(out, "setenv LS_COLORS '");
        out.write(&acc.b[..acc.n]);
        puts(out, "'\n");
    }
    0
}