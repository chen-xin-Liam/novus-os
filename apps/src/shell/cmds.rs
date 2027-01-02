//! Built-in commands for `nsh`.
//!
//! Every builtin matches the signature `fn(&mut Shell, &Cmd, &mut Stdin, &mut dyn
//! Sink) -> i32`, so they can read their arguments out of the parsed [`Cmd`],
//! read their standard input in chunks, and write to the active [`Sink`]
//! (terminal or a capture buffer). External commands are resolved through
//! `sinfo::spawn_name` by [`run`]; there is no exec, so a builtin that needs
//! another program simply runs it as a nested pipeline stage.

use super::{to_str, Capture, Cmd, HASH_PATH_MAX, MAX_ARGS, PATH_MAX, Shell, Sink, Stdin};
use super::cc::cmd_cc;
use super::cut::cmd_cut;
use super::dirstack::{cmd_dirs, cmd_popd, cmd_pushd};
use super::uniq::cmd_uniq;
use super::tr::cmd_tr;
use super::seq::cmd_seq;
use super::fold::cmd_fold;
use super::expand::cmd_expand;
use super::unexpand::cmd_unexpand;
use super::paste::cmd_paste;
use super::tee::cmd_tee;
use super::comm::cmd_comm;
use super::base32::cmd_base32;
use super::base64::cmd_base64;
use super::pathops::{cmd_basename, cmd_dirname};
use super::rev::cmd_rev;
use super::awk::cmd_awk;
use super::bc::cmd_bc;
use super::dc::cmd_dc;
use super::cksum::cmd_cksum;
use super::cmp::cmd_cmp;
use super::tac::cmd_tac;
use super::truncate::cmd_truncate;
use super::split::cmd_split;
use super::csplit::cmd_csplit;
use super::nl::cmd_nl;
use super::md5sum::cmd_md5sum;
use super::sha1sum::cmd_sha1sum;
use super::sha224sum::cmd_sha224sum;
use super::sha256sum::cmd_sha256sum;
use super::sha384sum::cmd_sha384sum;
use super::sha512sum::cmd_sha512sum;
use super::sha3sum::cmd_sha3sum;
use super::sort::cmd_sort;
use super::od::cmd_od;
use super::join::cmd_join;
use super::sed::{cmd_sed, compile_re, re_capture_at, re_has_groups, ReProg};
use super::shuf::cmd_shuf;
use super::tsort::cmd_tsort;
use super::fmt::cmd_fmt;
use super::sum::cmd_sum;
use super::fslink::{cmd_link, cmd_unlink};
use super::patch::cmd_patch;
use super::sync::cmd_sync;
use super::ident::{cmd_arch, cmd_groups, cmd_logname};
use super::basenc::cmd_basenc;
use super::pathchk::cmd_pathchk;
use super::printenv::cmd_printenv;
use super::b2sum::cmd_b2sum;
use super::dd::cmd_dd;
use super::pr::cmd_pr;
use super::diff::{cmd_diff, cmd_sdiff};
use super::shred::cmd_shred;
use super::help::TOPICS;
use super::host::{cmd_domainname, cmd_dnsdomainname, cmd_hostname, cmd_nisdomainname, cmd_ypdomainname};
use super::file::cmd_file;
use super::cal::cmd_cal;
use super::dircolors::cmd_dircolors;
use super::strings::cmd_strings;
use super::xxd::cmd_xxd;
use super::column::cmd_column;
use super::factor::cmd_factor;
use super::nproc::cmd_nproc;
use super::hostid::cmd_hostid;
use super::tty::cmd_tty;
use super::users::cmd_users;
use super::uptime::cmd_uptime;
use super::who::cmd_who;
use super::umask::cmd_umask;
use super::letcmd::cmd_let;
use super::getopts::cmd_getopts;
use super::numfmt::cmd_numfmt;
use super::xargs::cmd_xargs;
use super::archive_cli::{
    cmd_7z, cmd_extract, cmd_tar, cmd_un7z, cmd_unrar, cmd_untar, cmd_unzip,
};
use super::update::cmd_update;
use super::wcwidth::width as wcwidth;
use super::search::{cmd_find, cmd_grep};
use crate::fs;
use crate::sinfo;
use crate::sys;

/* ---- output helpers ---------------------------------------------------- */

fn puts(out: &mut dyn Sink, s: &str) {
    out.write(s.as_bytes());
}

fn putb(out: &mut dyn Sink, b: &[u8]) {
    out.write(b);
}

fn putc(out: &mut dyn Sink, c: u8) {
    out.write(&[c]);
}

/// Resolve a GNU-style long option prefix against `opts` in table order.
/// Returns `(first_matching_index, match_count)`; exact matches win.
fn long_resolve_table(key: &[u8], opts: &[&[u8]]) -> (usize, usize) {
    let mut first = 0usize;
    let mut count = 0usize;
    let mut exact: Option<usize> = None;
    let mut i = 0usize;
    while i < opts.len() {
        if opts[i].starts_with(key) {
            if count == 0 {
                first = i;
            }
            count += 1;
            if opts[i].len() == key.len() {
                exact = Some(i);
            }
        }
        i += 1;
    }
    if let Some(e) = exact { (e, 1) } else { (first, count) }
}

fn long_ambig_msg(prog: &str, tok: &[u8], key: &[u8], opts: &[&[u8]], out: &mut dyn Sink) {
    puts(out, prog);
    puts(out, ": option '");
    putb(out, tok);
    puts(out, "' is ambiguous; possibilities:");
    let mut i = 0usize;
    while i < opts.len() {
        if opts[i].starts_with(key) {
            puts(out, " '--");
            putb(out, opts[i]);
            puts(out, "'");
        }
        i += 1;
    }
    puts(out, "\nTry '");
    puts(out, prog);
    puts(out, " --help' for more information.\n");
}


/* GNU getopt_long-style helper for the option tables below.  `tok` is the
 * original `--...` argument; `table` pairs every long name (including hidden
 * aliases, in GNU's order) with an id.  Empty keys match every entry, so
 * `--=` and `--=x` report the same candidate list as coreutils.  Returns the
 * id, the `=VALUE` part when present (raw bytes), and the canonical name. */
pub(super) fn long_opt_table<'a>(
    prog: &str,
    tok: &'a [u8],
    table: &[(&'static [u8], u8)],
    out: &mut dyn Sink,
) -> Result<(u8, Option<&'a [u8]>, &'static [u8]), ()> {
    let body = &tok[2..];
    let eq_at = body.iter().position(|&c| c == b'=');
    let key: &[u8] = match eq_at { Some(q) => &body[..q], None => body };
    let mut exact: Option<usize> = None;
    let mut hit: Option<usize> = None;
    let mut nmatch = 0usize;
    let mut ti = 0usize;
    while ti < table.len() {
        let name = table[ti].0;
        if name.starts_with(key) {
            if name.len() == key.len() {
                exact = Some(ti);
                nmatch = 1;
                break;
            }
            if hit.is_none() {
                hit = Some(ti);
            }
            nmatch += 1;
        }
        ti += 1;
    }
    if nmatch == 0 {
        puts(out, prog);
        puts(out, ": unrecognized option '");
        putb(out, tok);
        puts(out, "'\nTry '");
        puts(out, prog);
        puts(out, " --help' for more information.\n");
        return Err(());
    }
    if nmatch > 1 {
        puts(out, prog);
        puts(out, ": option '");
        putb(out, tok);
        puts(out, "' is ambiguous; possibilities:");
        let mut qi = 0usize;
        while qi < table.len() {
            if table[qi].0.starts_with(key) {
                puts(out, " '--");
                putb(out, table[qi].0);
                puts(out, "'");
            }
            qi += 1;
        }
        puts(out, "\nTry '");
        puts(out, prog);
        puts(out, " --help' for more information.\n");
        return Err(());
    }
    let (name, id) = table[exact.or(hit).unwrap()];
    let val = match eq_at { Some(q) => Some(&body[q + 1..]), None => None };
    Ok((id, val, name))
}

/// Reject `--name=value` for a long option that takes no argument, with the
/// GNU coreutils diagnostic shape shared by rm/cp/mv/ln.
fn long_no_arg(prog: &str, name: &[u8], out: &mut dyn Sink) -> i32 {
    puts(out, prog);
    puts(out, ": option '--");
    putb(out, name);
    puts(out, "' doesn't allow an argument\nTry '");
    puts(out, prog);
    puts(out, " --help' for more information.\n");
    1
}

/* Same getopt_long lookup, but for tools (diffutils, patch) whose "Try"
 * line also carries the program-name prefix. */
pub(super) fn long_opt_table_p<'a>(
    prog: &str,
    tok: &'a [u8],
    table: &[(&'static [u8], u8)],
    out: &mut dyn Sink,
) -> Result<(u8, Option<&'a [u8]>, &'static [u8]), ()> {
    let body = &tok[2..];
    let eq_at = body.iter().position(|&c| c == b'=');
    let key: &[u8] = match eq_at { Some(q) => &body[..q], None => body };
    let mut exact: Option<usize> = None;
    let mut hit: Option<usize> = None;
    let mut nmatch = 0usize;
    let mut ti = 0usize;
    while ti < table.len() {
        let name = table[ti].0;
        if name.starts_with(key) {
            if name.len() == key.len() {
                exact = Some(ti);
                nmatch = 1;
                break;
            }
            if hit.is_none() {
                hit = Some(ti);
            }
            nmatch += 1;
        }
        ti += 1;
    }
    if nmatch == 0 {
        puts(out, prog);
        puts(out, ": unrecognized option '");
        putb(out, tok);
        puts(out, "'\n");
        puts(out, prog);
        puts(out, ": Try '");
        puts(out, prog);
        puts(out, " --help' for more information.\n");
        return Err(());
    }
    if nmatch > 1 {
        puts(out, prog);
        puts(out, ": option '");
        putb(out, tok);
        puts(out, "' is ambiguous; possibilities:");
        let mut qi = 0usize;
        while qi < table.len() {
            if table[qi].0.starts_with(key) {
                puts(out, " '--");
                putb(out, table[qi].0);
                puts(out, "'");
            }
            qi += 1;
        }
        puts(out, "\n");
        puts(out, prog);
        puts(out, ": Try '");
        puts(out, prog);
        puts(out, " --help' for more information.\n");
        return Err(());
    }
    let (name, id) = table[exact.or(hit).unwrap()];
    let val = match eq_at { Some(q) => Some(&body[q + 1..]), None => None };
    Ok((id, val, name))
}

fn unsupported_opt(prog: &str, long: bool, name: &[u8], out: &mut dyn Sink) -> i32 {
    puts(out, prog);
    puts(out, ": option '");
    if long {
        puts(out, "--");
    } else {
        puts(out, "-");
    }
    putb(out, name);
    puts(out, "' is not supported in nsh\n");
    1
}

/* Error-channel variants: on a normal sink these are identical to puts/putb/
 * putc; `printf -v`'s VarSink uses write_err to keep diagnostics out of the
 * variable while still showing them to the user. */
fn eputs(out: &mut dyn Sink, s: &str) {
    out.write_err(s.as_bytes());
}

fn eputb(out: &mut dyn Sink, b: &[u8]) {
    out.write_err(b);
}

fn eputc(out: &mut dyn Sink, c: u8) {
    out.write_err(&[c]);
}

fn put_dec(out: &mut dyn Sink, mut v: u64) {
    if v == 0 {
        putc(out, b'0');
        return;
    }
    let mut tmp = [0u8; 20];
    let mut n = 0;
    while v > 0 && n < 20 {
        tmp[n] = b'0' + (v % 10) as u8;
        v /= 10;
        n += 1;
    }
    while n > 0 {
        n -= 1;
        putc(out, tmp[n]);
    }
}

fn put_size(out: &mut dyn Sink, bytes: u64, human: bool) {
    if human {
        if bytes >= 1024 * 1024 {
            put_dec(out, bytes / (1024 * 1024));
            putc(out, b'M');
        } else if bytes >= 1024 {
            put_dec(out, bytes / 1024);
            putc(out, b'K');
        } else {
            put_dec(out, bytes);
        }
    } else {
        put_dec(out, bytes);
    }
}

fn starts_with(hay: &[u8], prefix: &[u8]) -> bool {
    hay.len() >= prefix.len() && &hay[..prefix.len()] == prefix
}

fn ends_with(hay: &[u8], suffix: &[u8]) -> bool {
    hay.len() >= suffix.len() && &hay[hay.len() - suffix.len()..] == suffix
}

/// Join `parent` and `name` into `out` (inserting `/`), returning the length.
fn join_path(parent: &[u8], name: &[u8], out: &mut [u8]) -> usize {
    let mut n = 0;
    for &b in parent.iter() {
        if n < out.len() {
            out[n] = b;
            n += 1;
        }
    }
    if n > 0 && n < out.len() && out[n - 1] != b'/' {
        out[n] = b'/';
        n += 1;
    }
    for &b in name.iter() {
        if n < out.len() {
            out[n] = b;
            n += 1;
        }
    }
    n
}

/// Last path component of a source operand for copying or moving it into an
/// existing destination directory. Trailing slashes are stripped first, so
/// `cp -r src/ dst` creates `dst/src` (not `dst` itself) and `mv src/ dst`
/// renames `src` to `dst/src`, matching POSIX/GNU. A source that is only
/// slashes yields an empty name and keeps the destination as written.
fn source_leaf(src: &[u8]) -> &[u8] {
    let mut end = src.len();
    while end > 0 && src[end - 1] == b'/' {
        end -= 1;
    }
    let mut i = end;
    while i > 0 && src[i - 1] != b'/' {
        i -= 1;
    }
    &src[i..end]
}

/// The applications `spawn_name` can start, in the kernel's own table order
/// (`kernel/apps.c`). This list had drifted: `browser`, `hello`, `imgview`,
/// `oobe` and `dwm` were registered and runnable, yet `which browser` said
/// "not found" and Tab never offered them, because only the first nine rows
/// were copied here. Keep it in step with `g_apps`.
const KNOWN_APPS: &[&str] = &[
    "fileman", "taskman", "settings", "netman", "session", "setup", "nsh", "devmgmt", "novusd",
    "dwm", "hello", "imgview", "pdfview", "oobe", "browser",
    /* 应用套件：与 g_apps 表尾保持同步。 */
    "calc", "notepad", "paint", "charmap", "fontview", "clock", "perfmon", "eventvwr",
    "resmon", "services", "regedit", "diskmgmt", "cleandisk", "cmd", "control", "winver",
    "taskbar", "calendar", "dxdiag", "unitconv", "stopwatch",
];

/// Where the kernel seeds those applications (`kernel/sysapps.h`): one NUC
/// file per row of the table, on a root that is writable.
const SYSAPP_DIR: &str = "/Novus/bin";
const SYSAPP_EXT: &str = ".nuc";

type Bfn = fn(&mut Shell, &Cmd, &mut Stdin, &mut dyn Sink) -> i32;

pub(super) fn is_builtin(name: &[u8]) -> bool {
    BUILTINS.iter().any(|(n, _)| n.as_bytes() == name)
}

/// Visit every word that can start a command line: the built-ins, then the
/// applications the shell can spawn from `/bin`. Tab completion in the
/// terminal walks this list instead of keeping a second hand-written copy,
/// which is how `help` and the dispatcher once drifted apart.
pub fn each_command(mut f: impl FnMut(&str)) {
    for (n, _) in BUILTINS.iter() {
        f(n);
    }
    for a in KNOWN_APPS.iter() {
        f(a);
    }
}

fn lookup_builtin(name: &[u8]) -> Option<Bfn> {
    for (n, f) in BUILTINS.iter() {
        if n.as_bytes() == name {
            return Some(*f);
        }
    }
    None
}

/* ---- builtins ---------------------------------------------------------- */

/* Options shared by the directory lister and the recursive walker. `-F`
 * classify only has a directory suffix to add because NovusFS exposes no
 * execute bit or symlinks; `-S` still sorts by `fs::stat` size. */
#[derive(Clone, Copy)]
struct LsOpts<'a> {
    all: bool,
    almost_all: bool,
    long: bool,
    human: bool,
    one: bool,
    reverse: bool,
    classify: bool,
    inode: bool,
    dirs_first: bool,
    sort_size: bool,
    sort_ext: bool,
    sort_none: bool,
    comma: bool,
    quote_c: bool,
    color: u8,
    hide: [&'a [u8]; 16],
    hide_n: usize,
    ignore: [&'a [u8]; 16],
    ignore_n: usize,
}

impl LsOpts<'_> {
    fn hidden(&self, name: &[u8]) -> bool {
        /* GNU ls defines --hide as "do not list implied entries" and -a/-A
         * overrides it; --ignore still applies to directory reads under -a. */
        if !self.all && !self.almost_all {
            for i in 0..self.hide_n {
                if super::path::glob_match(self.hide[i], name) { return true; }
            }
        }
        for i in 0..self.ignore_n {
            if super::path::glob_match(self.ignore[i], name) { return true; }
        }
        false
    }
}

#[derive(Clone, Copy)]
struct LsItem<'a> {
    name: &'a [u8],
    mode: u16,
    size: u64,
}

/// Forward listing order, before the effect of `-r`: `--group-directories-first`
/// puts directories ahead of everything else regardless of `-r`; within a
/// group `-S` orders largest first with name ties, otherwise by name. `-r`
/// reverses the within-group order, matching GNU ls (which keeps directories
/// first when both `-r` and `--group-directories-first` are given).
fn ls_cmp(a: &LsItem, b: &LsItem, opts: &LsOpts) -> core::cmp::Ordering {
    use core::cmp::Ordering;
    if opts.dirs_first {
        let ad = a.mode == fs::MODE_DIR;
        let bd = b.mode == fs::MODE_DIR;
        if ad != bd {
            return if ad { Ordering::Less } else { Ordering::Greater };
        }
    }
    let ord = if opts.sort_none {
        a.name.cmp(b.name)
    } else if opts.sort_size {
        b.size.cmp(&a.size).then_with(|| a.name.cmp(b.name))
    } else if opts.sort_ext {
        ls_ext(a.name).cmp(ls_ext(b.name)).then_with(|| a.name.cmp(b.name))
    } else {
        a.name.cmp(b.name)
    };
    if opts.reverse { ord.reverse() } else { ord }
}

/// Extension used by `ls -X/--sort=extension`: bytes after the last dot
/// (a leading dot counts, so `.bashrc` sorts under `bashrc`; names without a
/// dot or ending in a dot have the empty extension).
fn ls_ext(name: &[u8]) -> &[u8] {
    let mut i = name.len();
    while i > 0 {
        i -= 1;
        if name[i] == b'.' {
            return &name[i + 1..];
        }
    }
    b""
}

fn ls_item_size(abs: &[u8], name: &[u8], need_size: bool) -> u64 {
    if !need_size {
        return 0;
    }
    let mut full = [0u8; PATH_MAX];
    let fl = join_path(abs, name, &mut full);
    if fl == 0 || fl >= PATH_MAX {
        return 0;
    }
    fs::stat(to_str(&full[..fl])).map(|s| s.size as u64).unwrap_or(0)
}

fn ls_dec_digits(mut v: u64) -> usize {
    let mut d = 1usize;
    while v >= 10 { v /= 10; d += 1; }
    d
}

fn ls_put_ino(out: &mut dyn Sink, ino: u64, width: usize) {
    let d = ls_dec_digits(ino);
    for _ in d..width {
        putc(out, b' ');
    }
    put_dec(out, ino);
}

/// Find the inode of a normalized absolute path by reading its parent
/// directory entry (SYS_STAT has no inode field). Falls back to 0 when the
/// backend does not report it.
fn ls_lookup_ino(abs: &[u8]) -> u64 {
    if abs.is_empty() { return 0; }
    let (parent, leaf): (&[u8], &[u8]) = if abs == b"/" {
        (b"/", b".")
    } else {
        let mut sl = abs.len();
        while sl > 0 && abs[sl - 1] != b'/' { sl -= 1; }
        let plen = if sl <= 1 { 1 } else { sl - 1 };
        (&abs[..plen], &abs[sl..])
    };
    let Some(fd) = fs::opendir(to_str(parent)) else { return 0; };
    let mut ino = 0u64;
    while let Some(Some(e)) = fs::readdir(fd) {
        if e.name().as_bytes() == leaf {
            ino = e.ino as u64;
            break;
        }
    }
    fs::close(fd);
    ino
}

fn ls_visibility_ok(nb: &[u8], opts: &LsOpts) -> bool {
    if nb.is_empty() || nb.len() > 64 {
        return false;
    }
    if !opts.all {
        if (nb == b"." || nb == b"..") && opts.almost_all {
            return false;
        }
        if nb[0] == b'.' && !opts.almost_all {
            return false;
        }
    }
    !opts.hidden(nb)
}

fn ls_put_name(out: &mut dyn Sink, name: &[u8], mode: u16, opts: &LsOpts) {
    let colored = opts.color == 2 && mode == fs::MODE_DIR;
    if colored {
        puts(out, "\x1b[34m");
    }
    if opts.quote_c {
        putc(out, b'"');
        for &c in name {
            match c {
                b'"' | b'\\' => { putc(out, b'\\'); putc(out, c); }
                0x20..=0x7e => putc(out, c),
                _ => {
                    putc(out, b'\\');
                    putc(out, b'0' + ((c >> 6) & 7));
                    putc(out, b'0' + ((c >> 3) & 7));
                    putc(out, b'0' + (c & 7));
                }
            }
        }
        putc(out, b'"');
    } else {
        putb(out, name);
    }
    if colored {
        puts(out, "\x1b[0m");
    }
    if opts.classify && mode == fs::MODE_DIR {
        putc(out, b'/');
    }
}

/* One directory's entries, printed while walking instead of collected into a
 * fixed 64-slot table: any directory with more than 64 entries used to list
 * silently short, which makes an install see only part of its directory. The
 * descriptor is closed before returning so the recursive walk below starts
 * each level with the whole fd table free. */
fn ls_list(out: &mut dyn Sink, shown: &str, abs: &[u8], opts: &LsOpts, status: &mut i32) {
    /* Entries used to come out in whatever order the directory handed them
     * back (creation order on NovusFS), so `ls` of the same directory showed
     * different orders depending on how files had been written. Pick the
     * next entry in the selected order on every pass instead: one entry per
     * pass, each pass opens the directory, scans it and closes it again, so
     * no fixed table caps the directory size and at most one descriptor is
     * open at a time. Names are at most 57 bytes (fs::DirEntry), 64 holds one. */
    let mut prev_name = [0u8; 64];
    let mut prev_len = 0usize;
    let mut prev_mode = 0u16;
    let mut prev_size = 0u64;
    let mut prev_ord = 0usize;
    let mut have_prev = false;
    let mut any = false;
    let mut ino_width = 1usize;
    if opts.inode {
        let mut max_ino = 0u64;
        if let Some(fd) = fs::opendir(shown) {
            while let Some(Some(e)) = fs::readdir(fd) {
                let nb = e.name().as_bytes();
                if ls_visibility_ok(nb, opts) && (e.ino as u64) > max_ino {
                    max_ino = e.ino as u64;
                }
            }
            fs::close(fd);
        }
        ino_width = ls_dec_digits(max_ino);
    }
    loop {
        let fd = match fs::opendir(shown) {
            Some(fd) => fd,
            None => {
                puts(out, "ls: ");
                putb(out, abs);
                puts(out, ": cannot open\n");
                *status = 1;
                return;
            }
        };
        let mut best = [0u8; 64];
        let mut best_len = 0usize;
        let mut best_mode = 0u16;
        let mut best_size = 0u64;
        let mut best_ino = 0u64;
        let mut best_ord = 0usize;
        let mut seen = 0usize;
        let mut found = false;
        while let Some(Some(e)) = fs::readdir(fd) {
            let nm = e.name();
            let nb = nm.as_bytes();
            if !ls_visibility_ok(nb, opts) {
                continue;
            }
            let ord = seen;
            seen += 1;
            let sz = ls_item_size(abs, nb, opts.sort_size);
            if opts.sort_none {
                if have_prev && ord <= prev_ord {
                    continue;
                }
                best[..nb.len()].copy_from_slice(nb);
                best_len = nb.len();
                best_mode = e.mode;
                best_size = sz;
                best_ino = e.ino as u64;
                best_ord = ord;
                found = true;
                break;
            }
            let cand = LsItem { name: nb, mode: e.mode, size: sz };
            if have_prev {
                let p = LsItem { name: &prev_name[..prev_len], mode: prev_mode, size: prev_size };
                if ls_cmp(&cand, &p, opts) != core::cmp::Ordering::Greater {
                    continue;
                }
            }
            let better = if !found {
                true
            } else {
                let b = LsItem { name: &best[..best_len], mode: best_mode, size: best_size };
                ls_cmp(&cand, &b, opts) == core::cmp::Ordering::Less
            };
            if better {
                best[..nb.len()].copy_from_slice(nb);
                best_len = nb.len();
                best_mode = e.mode;
                best_size = sz;
                best_ino = e.ino as u64;
                found = true;
            }
        }
        fs::close(fd);
        if !found {
            break;
        }
        let nb = &best[..best_len];
        if opts.long {
            if opts.inode {
                ls_put_ino(out, best_ino, ino_width);
                putc(out, b' ');
            }
            putc(out, if best_mode == fs::MODE_DIR { b'd' } else { b'-' });
            putc(out, b' ');
            let mut full = [0u8; PATH_MAX];
            let fl = join_path(abs, nb, &mut full);
            let sz = fs::stat(to_str(&full[..fl]))
                .map(|s| s.size as u64)
                .unwrap_or(0);
            put_size(out, sz, opts.human);
            putc(out, b' ');
            ls_put_name(out, nb, best_mode, opts);
            putc(out, b'\n');
        } else if opts.one {
            if opts.inode {
                ls_put_ino(out, best_ino, ino_width);
                putc(out, b' ');
            }
            ls_put_name(out, nb, best_mode, opts);
            putc(out, b'\n');
        } else {
            /* Columns are separated by two spaces and nothing trails the last
             * name, as GNU ls does. Every entry used to carry a trailing space
             * (`a b \n`), and an empty directory printed a lone blank line. */
            if any {
                if opts.comma {
                    putc(out, b',');
                }
                putc(out, b' ');
                if !opts.comma {
                    putc(out, b' ');
                }
            }
            if opts.inode {
                ls_put_ino(out, best_ino, ino_width);
                putc(out, b' ');
            }
            ls_put_name(out, nb, best_mode, opts);
        }
        any = true;
        prev_name[..best_len].copy_from_slice(nb);
        prev_len = best_len;
        prev_mode = best_mode;
        prev_size = best_size;
        prev_ord = best_ord;
        have_prev = true;
    }
    if any && !opts.long && !opts.one {
        putc(out, b'\n');
    }
}

/* How far -R descends. Every level holds one directory descriptor while it
 * walks its children, and the fd table has 16 slots, so the cap is what keeps
 * the descent from running the table dry. A deeper tree is reported instead
 * of quietly cut. */
const LS_DEPTH_MAX: usize = 6;

/* Descend into every child directory of `abs`. The parent descriptor stays
 * open for the walk (readdir has no seek, so a second pass over the directory
 * would be the only alternative) and recursion reuses the same function one
 * level down. Dot entries are never followed: "." would make the walk stand
 * still and ".." would climb back into the parent it came from. */
fn ls_walk(out: &mut dyn Sink, shown: &str, abs: &[u8], disp: &[u8], opts: &LsOpts,
           depth: usize, status: &mut i32) {
    if depth >= LS_DEPTH_MAX {
        puts(out, "ls: ");
        putb(out, disp);
        puts(out, ": too deep, -R stops here\n");
        *status = 1;
        return;
    }
    /* Visit child directories in the selected order, like ls_list does for
     * names: each pass opens the directory, picks the next child directory
     * after the previous one, closes the directory and then lists and
     * descends. The parent descriptor is not held open during the descent, so
     * recursion still uses at most one descriptor per active level. */
    let mut prev_name = [0u8; 64];
    let mut prev_len = 0usize;
    let mut prev_size = 0u64;
    let mut prev_ord = 0usize;
    let mut have_prev = false;
    loop {
        let fd = match fs::opendir(shown) {
            Some(fd) => fd,
            None => {
                puts(out, "ls: ");
                putb(out, disp);
                puts(out, ": cannot open\n");
                *status = 1;
                return;
            }
        };
        let mut best = [0u8; 64];
        let mut best_len = 0usize;
        let mut best_size = 0u64;
        let mut best_ord = 0usize;
        let mut seen = 0usize;
        let mut found = false;
        loop {
            let e = match fs::readdir(fd) {
                Some(Some(e)) => e,
                _ => break,
            };
            let nm = e.name();
            let nb = nm.as_bytes();
            if e.mode != fs::MODE_DIR || nb == b"." || nb == b".." {
                continue;
            }
            if nb.is_empty() || nb.len() > 64 {
                continue;
            }
            if opts.hidden(nb) {
                continue;
            }
            let ord = seen;
            seen += 1;
            let sz = ls_item_size(abs, nb, opts.sort_size);
            if opts.sort_none {
                if have_prev && ord <= prev_ord {
                    continue;
                }
                best[..nb.len()].copy_from_slice(nb);
                best_len = nb.len();
                best_size = sz;
                best_ord = ord;
                found = true;
                break;
            }
            let cand = LsItem { name: nb, mode: e.mode, size: sz };
            if have_prev {
                let p = LsItem { name: &prev_name[..prev_len], mode: fs::MODE_DIR, size: prev_size };
                if ls_cmp(&cand, &p, opts) != core::cmp::Ordering::Greater {
                    continue;
                }
            }
            let better = if !found {
                true
            } else {
                let b = LsItem { name: &best[..best_len], mode: fs::MODE_DIR, size: best_size };
                ls_cmp(&cand, &b, opts) == core::cmp::Ordering::Less
            };
            if better {
                best[..nb.len()].copy_from_slice(nb);
                best_len = nb.len();
                best_size = sz;
                found = true;
            }
        }
        fs::close(fd);
        if !found {
            break;
        }
        let nb = &best[..best_len];
        prev_name[..best_len].copy_from_slice(nb);
        prev_len = best_len;
        prev_size = best_size;
        prev_ord = best_ord;
        have_prev = true;
        let mut full = [0u8; PATH_MAX];
        let fl = join_path(abs, nb, &mut full);
        if fl == 0 || fl >= PATH_MAX {
            puts(out, "ls: ");
            putb(out, abs);
            puts(out, ": path too long to recurse\n");
            *status = 1;
            continue;
        }
        /* Headers keep the operand's own spelling (`x/y:`), the way any
         * other ls prints them; the absolute path is only what opendir and
         * stat are given. A run that mixed the two spellings made the same
         * tree look like two different trees. */
        let mut dfull = [0u8; PATH_MAX];
        let mut dl = disp.len();
        let mut dok = true;
        if dl > 0 {
            if dl + 1 > PATH_MAX {
                dok = false;
            } else {
                dfull[..dl].copy_from_slice(disp);
                if disp[dl - 1] != b'/' {
                    dfull[dl] = b'/';
                    dl += 1;
                }
            }
        }
        if dok {
            if dl + nb.len() > PATH_MAX {
                dok = false;
            } else {
                dfull[dl..dl + nb.len()].copy_from_slice(nb);
                dl += nb.len();
            }
        }
        let dpath: &[u8] = if dok { &dfull[..dl] } else { nb };
        putc(out, b'\n');
        putb(out, dpath);
        puts(out, ":\n");
        ls_list(out, to_str(&full[..fl]), &full[..fl], opts, status);
        ls_walk(out, to_str(&full[..fl]), &full[..fl], dpath, opts, depth + 1, status);
    }
}

const LS_HELP: &[u8] = b"Usage: ls [OPTION]... [FILE]...\nList directory contents.\n\n  -a, --all         show entries starting with '.'\n  -l                long listing (mode, size, name)\n  -R, --recursive   list subdirectories recursively\n  -1                one entry per line\n  -d, --directory   list directory names themselves\n  -h, --human-readable  print sizes with unit suffixes\n  --help            display this help and exit\n  --version         output version information and exit\n";

fn cmd_ls(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut opts = LsOpts {
        all: false, almost_all: false, long: false, human: false, one: false, reverse: false,
        classify: false, inode: false, dirs_first: false, sort_size: false, sort_ext: false,
        sort_none: false, comma: false, quote_c: false, color: 0,
        hide: [&[]; 16], hide_n: 0, ignore: [&[]; 16], ignore_n: 0,
    };
    let mut recursive = false;
    let mut list_dirs = false;
    let mut paths: [&[u8]; MAX_ARGS] = [&[]; MAX_ARGS];
    let mut pc = 0;
    let mut opts_done = false;
    let mut want_hide = false;
    let mut want_ignore = false;
    for k in 1..cmd.argc {
        let a = cmd.argv[k];
        if want_hide || want_ignore {
            if want_hide && opts.hide_n < 16 {
                opts.hide[opts.hide_n] = a;
                opts.hide_n += 1;
            } else if want_ignore && opts.ignore_n < 16 {
                opts.ignore[opts.ignore_n] = a;
                opts.ignore_n += 1;
            }
            want_hide = false;
            want_ignore = false;
            continue;
        }
        if !opts_done && a == b"--" {
            opts_done = true;
        } else if !opts_done && a.len() > 1 && a[0] == b'-' {
            if a == b"--help" {
                out.write(LS_HELP);
                return 0;
            }
            if a == b"--version" {
                puts(out, "ls (Novus OS nsh) 1.0\n");
                return 0;
            }
            if a == b"--all" {
                opts.all = true;
                continue;
            }
            if a == b"--almost-all" {
                opts.almost_all = true;
                continue;
            }
            if a == b"--human-readable" {
                opts.human = true;
                continue;
            }
            if a == b"--reverse" {
                opts.reverse = true;
                continue;
            }
            if a == b"--classify" {
                opts.classify = true;
                continue;
            }
            if a == b"--inode" {
                opts.inode = true;
                continue;
            }
            if a == b"--group-directories-first" {
                opts.dirs_first = true;
                continue;
            }
            if a == b"--hide" {
                want_hide = true;
                continue;
            }
            if a == b"--ignore" {
                want_ignore = true;
                continue;
            }
            if let Some(v) = a.strip_prefix(b"--hide=") {
                if opts.hide_n < 16 {
                    opts.hide[opts.hide_n] = v;
                    opts.hide_n += 1;
                }
                continue;
            }
            if let Some(v) = a.strip_prefix(b"--ignore=") {
                if opts.ignore_n < 16 {
                    opts.ignore[opts.ignore_n] = v;
                    opts.ignore_n += 1;
                }
                continue;
            }
            if a == b"--sort=size" {
                opts.sort_size = true;
                opts.sort_ext = false;
                opts.sort_none = false;
                continue;
            }
            if a == b"--sort=extension" {
                opts.sort_ext = true;
                opts.sort_size = false;
                opts.sort_none = false;
                continue;
            }
            if a == b"--sort=none" {
                opts.sort_none = true;
                opts.sort_size = false;
                opts.sort_ext = false;
                continue;
            }
            if a == b"--color" || a.starts_with(b"--color=") {
                let when = if a == b"--color" { &b"always"[..] } else { &a[8..] };
                if when == b"never" || when == b"auto" {
                    opts.color = 0;
                } else if when == b"always" {
                    opts.color = 2;
                } else {
                    puts(out, "ls: invalid argument '");
                    putb(out, when);
                    puts(out, "' for '--color'\n");
                    return 1;
                }
                continue;
            }
            if let Some(v) = a.strip_prefix(b"--quoting-style=") {
                if v == b"literal" {
                    opts.quote_c = false;
                } else if v == b"c" {
                    opts.quote_c = true;
                } else {
                    puts(out, "ls: invalid argument '");
                    putb(out, v);
                    puts(out, "' for '--quoting-style'\n");
                    return 1;
                }
                continue;
            }
            if a == b"--directory" {
                list_dirs = true;
                continue;
            }
            if a.starts_with(b"--") {
                puts(out, "ls: unrecognized option '");
                putb(out, a);
                puts(out, "'\nTry 'ls --help' for more information.\n");
                return 2;
            }
            for &f in &a[1..] {
                match f {
                    b'l' => opts.long = true,
                    b'a' => opts.all = true,
                    b'A' => opts.almost_all = true,
                    b'h' => opts.human = true,
                    b'R' => recursive = true,
                    b'1' => opts.one = true,
                    b'r' => opts.reverse = true,
                    b'd' => list_dirs = true,
                    b'F' => opts.classify = true,
                    b'i' => opts.inode = true,
                    b'S' => { opts.sort_size = true; opts.sort_ext = false; opts.sort_none = false; }
                    b'X' => { opts.sort_ext = true; opts.sort_size = false; opts.sort_none = false; }
                    b'U' => { opts.sort_none = true; opts.sort_size = false; opts.sort_ext = false; }
                    b'm' => opts.comma = true,
                    b'Q' => opts.quote_c = true,
                    b'N' => opts.quote_c = false,
                    _ => {
                        /* Silently dropping an unknown switch is worse than
                         * refusing it: `ls -R` listed only the top level and
                         * exited 0, so anything that asked for a recursive
                         * listing got one directory and believed it had the
                         * tree. A dashed option after `--` is a file name and
                         * is handled by the branch below. */
                        puts(out, "ls: invalid option -- '");
                        putc(out, f);
                        puts(out, "'\nTry 'ls --help' for more information.\n");
                        return 2;
                    }
                }
            }
        } else if pc < MAX_ARGS {
            paths[pc] = a;
            pc += 1;
        }
    }
    if want_hide || want_ignore {
        puts(out, if want_hide {
            "ls: option '--hide' requires an argument\nTry 'ls --help' for more information.\n"
        } else {
            "ls: option '--ignore' requires an argument\nTry 'ls --help' for more information.\n"
        });
        return 2;
    }
    if pc == 0 {
        paths[0] = b".";
        pc = 1;
    }
    let mut status = 0;
    for pi in 0..pc {
        if paths[pi].is_empty() {
            puts(out, "ls: cannot access '': No such file or directory\n");
            status = 2;
            continue;
        }
        let mut abs = [0u8; PATH_MAX];
        let n = shell.abs_path(paths[pi], &mut abs);
        if n == 0 {
            puts(out, "ls: ");
            putb(out, paths[pi]);
            puts(out, ": path too long\n");
            status = 1;
            continue;
        }
        let ap = to_str(&abs[..n]);
        if fs::stat_code(ap) == fs::ERR_DENIED {
            puts(out, "ls: ");
            putb(out, paths[pi]);
            puts(out, ": permission denied (no session)\n");
            status = 1;
            continue;
        }
        match fs::stat(ap) {
            None => {
                puts(out, "ls: cannot access '");
                putb(out, paths[pi]);
                puts(out, "': No such file or directory\n");
                status = 2;
            }
            Some(st) => {
                if st.mode == fs::MODE_DIR && !list_dirs {
                    /* -R needs a header per directory, and so does any run
                     * with more than one operand: without it the second
                     * tree's entries look like the first one's. */
                    if pc > 1 || recursive {
                        putb(out, paths[pi]);
                        puts(out, ":\n");
                    }
                    ls_list(out, ap, &abs[..n], &opts, &mut status);
                    if recursive {
                        ls_walk(out, ap, &abs[..n], paths[pi], &opts, 0, &mut status);
                    }
                } else {
                    let exp_ino = if opts.inode { ls_lookup_ino(&abs[..n]) } else { 0 };
                    if opts.long {
                        if opts.inode {
                            ls_put_ino(out, exp_ino, 1);
                            putc(out, b' ');
                        }
                        putc(out, if st.mode == fs::MODE_DIR { b'd' } else { b'-' });
                        putc(out, b' ');
                        put_size(out, st.size as u64, opts.human);
                        putc(out, b' ');
                        ls_put_name(out, paths[pi], st.mode, &opts);
                        putc(out, b'\n');
                        continue;
                    }
                    if opts.inode {
                        ls_put_ino(out, exp_ino, 1);
                        putc(out, b' ');
                    }
                    ls_put_name(out, paths[pi], st.mode, &opts);
                    putc(out, b'\n');
                }
            }
        }
    }
    status
}

const CD_USAGE: &str = "cd: usage: cd [-L|[-P [-e]] [-@]] [dir]\n";

fn cmd_cd(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    /* Operands and switches. The command used to read argv[1] and nothing
     * else, so `cd -` looked for a directory literally named "-" (the shell
     * never recorded OLDPWD at all) and `cd /a /b` silently went to /a and
     * exited 0, which is how a script that mis-quoted a path ended up in the
     * wrong directory believing it had failed. -L/-P are the logical versus
     * physical spelling of the same normalized path here, so they are
     * accepted and do nothing; anything else aborts the command. */
    let mut operand: Option<&[u8]> = None;
    let mut extra = 0usize;
    let mut dash = false;
    let mut opts_done = false;
    for k in 1..cmd.argc {
        let a = cmd.argv[k];
        if !opts_done && a == b"--" {
            opts_done = true;
        } else if !opts_done && a == b"-" {
            dash = true;
        } else if !opts_done && a.len() > 1 && a[0] == b'-' {
            if a.starts_with(b"--") {
                puts(out, "cd: --: invalid option\n");
                puts(out, CD_USAGE);
                return 2;
            }
            for &f in &a[1..] {
                match f {
                    b'L' | b'P' | b'e' | b'@' => {}
                    _ => {
                        puts(out, "cd: -");
                        putc(out, f);
                        puts(out, ": invalid option\n");
                        puts(out, CD_USAGE);
                        return 2;
                    }
                }
            }
        } else if operand.is_none() {
            operand = Some(a);
        } else {
            extra += 1;
        }
    }
    if extra > 0 || (dash && operand.is_some()) {
        puts(out, "cd: too many arguments\n");
        return 1;
    }
    /* `cd -` returns to OLDPWD and names the directory it landed in, which is
     * what makes `cd -` usable when the two paths look alike. */
    let mut back = [0u8; PATH_MAX];
    let back_len;
    let target: &[u8] = if dash {
        match shell.get_var(b"OLDPWD") {
            Some(v) => {
                back_len = v.len().min(PATH_MAX);
                back[..back_len].copy_from_slice(&v[..back_len]);
                &back[..back_len]
            }
            None => {
                puts(out, "cd: OLDPWD not set\n");
                return 1;
            }
        }
    } else if let Some(t) = operand {
        t
    } else {
        shell.get_var(b"HOME").unwrap_or(b"/Users/alice")
    };
    let mut abs = [0u8; PATH_MAX];
    let n = shell.abs_path(target, &mut abs);
    if n == 0 {
        puts(out, "cd: path too long\n");
        return 1;
    }
    let ap = to_str(&abs[..n]);
    if fs::stat_code(ap) == fs::ERR_DENIED {
        puts(out, "cd: permission denied: ");
        putb(out, target);
        puts(out, " (no session)\n");
        return 1;
    }
    match fs::stat(ap) {
        Some(st) if st.mode == fs::MODE_DIR => {
            let mut prev = [0u8; PATH_MAX];
            let prev_len = shell.cwd_len;
            prev[..prev_len].copy_from_slice(&shell.cwd[..prev_len]);
            shell.cwd[..n].copy_from_slice(&abs[..n]);
            shell.cwd_len = n;
            shell.set_var(b"OLDPWD", &prev[..prev_len]);
            shell.set_var(b"PWD", &abs[..n]);
            if dash {
                putb(out, &abs[..n]);
                putc(out, b'\n');
            }
            0
        }
        Some(_) => {
            puts(out, "cd: ");
            putb(out, target);
            puts(out, ": Not a directory\n");
            1
        }
        None => {
            puts(out, "cd: ");
            putb(out, target);
            puts(out, ": No such file or directory\n");
            1
        }
    }
}

const PWD_HELP: &str = r#"Usage: pwd [OPTION]...
Print the full filename of the current working directory.

  -L, --logical   use PWD from environment, even if it contains symlinks
  -P, --physical  avoid all symlinks
      --help     display this help and exit
      --version  output version information and exit

If no option is specified, -P is assumed.

NOTE: your shell may have its own version of pwd, which usually supersedes
the version described here.  Please refer to your shell's documentation
for details about the options it supports.

GNU coreutils online help: <https://www.gnu.org/software/coreutils/>
Report any translation bugs to <https://translationproject.org/team/>
Full documentation <https://www.gnu.org/software/coreutils/pwd>
or available locally via: info '(coreutils) pwd invocation'
"#;

fn cmd_pwd(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    const LONGS: [(&[u8], u8); 4] = [
        (b"logical", 1), (b"physical", 2), (b"help", 3), (b"version", 4),
    ];
    let mut logical = false;
    let mut only_operands = false;
    let mut warned = false;
    let mut k = 1usize;
    while k < cmd.argc {
        let a = cmd.argv[k];
        if !only_operands && a == b"--" {
            only_operands = true;
            k += 1;
            continue;
        }
        if !only_operands && a.len() > 2 && a[0] == b'-' && a[1] == b'-' {
            let body = &a[2..];
            let eq_at = body.iter().position(|&c| c == b'=');
            let key: &[u8] = match eq_at { Some(q) => &body[..q], None => body };
            let mut exact: Option<usize> = None;
            let mut hit: Option<usize> = None;
            let mut count = 0usize;
            let mut ti = 0usize;
            while ti < LONGS.len() {
                let name = LONGS[ti].0;
                if name.starts_with(key) {
                    if name.len() == key.len() {
                        exact = Some(ti);
                        count = 1;
                        break;
                    }
                    if hit.is_none() {
                        hit = Some(ti);
                    }
                    count += 1;
                }
                ti += 1;
            }
            if count == 0 {
                puts(out, "pwd: unrecognized option '");
                putb(out, a);
                puts(out, "'\nTry 'pwd --help' for more information.\n");
                return 1;
            }
            if count > 1 {
                puts(out, "pwd: option '");
                putb(out, a);
                puts(out, "' is ambiguous; possibilities:");
                let mut qi = 0usize;
                while qi < LONGS.len() {
                    if LONGS[qi].0.starts_with(key) {
                        puts(out, " '--");
                        putb(out, LONGS[qi].0);
                        puts(out, "'");
                    }
                    qi += 1;
                }
                puts(out, "\nTry 'pwd --help' for more information.\n");
                return 1;
            }
            let (name, id) = LONGS[exact.or(hit).unwrap()];
            if eq_at.is_some() {
                puts(out, "pwd: option '--");
                putb(out, name);
                puts(out, "' doesn't allow an argument\nTry 'pwd --help' for more information.\n");
                return 1;
            }
            match id {
                1 => logical = true,
                2 => logical = false,
                3 => { puts(out, PWD_HELP); return 0; }
                _ => { puts(out, "pwd (Novus OS nsh) 1.0\n"); return 0; }
            }
            k += 1;
            continue;
        }
        if !only_operands && a.len() > 1 && a[0] == b'-' && a != b"-" {
            let mut j = 1usize;
            while j < a.len() {
                match a[j] {
                    b'L' => logical = true,
                    b'P' => logical = false,
                    ch => {
                        puts(out, "pwd: invalid option -- '");
                        putc(out, ch);
                        puts(out, "'\nTry 'pwd --help' for more information.\n");
                        return 1;
                    }
                }
                j += 1;
            }
            k += 1;
            continue;
        }
        warned = true;
        k += 1;
    }
    let _ = logical;
    puts(out, to_str(&shell.cwd[..shell.cwd_len]));
    putc(out, b'\n');
    if warned {
        puts(out, "pwd: ignoring non-option arguments\n");
    }
    0
}

const CAT_HELP: &str = r#"Usage: cat [OPTION]... [FILE]...
Concatenate FILE(s) to standard output.

With no FILE, or when FILE is -, read standard input.

  -A, --show-all           equivalent to -vET
  -b, --number-nonblank    number nonempty output lines, overrides -n
  -e                       equivalent to -vE
  -E, --show-ends          display $ at end of each line
  -n, --number             number all output lines
  -s, --squeeze-blank      suppress repeated empty output lines
  -t                       equivalent to -vT
  -T, --show-tabs          display TAB characters as ^I
  -u                       (ignored)
  -v, --show-nonprinting   use ^ and M- notation, except for LFD and TAB
      --help     display this help and exit
      --version  output version information and exit

Examples:
  cat f - g  Output f's contents, then standard input, then g's contents.
  cat        Copy standard input to standard output.

GNU coreutils online help: <https://www.gnu.org/software/coreutils/>
Report any translation bugs to <https://translationproject.org/team/>
Full documentation <https://www.gnu.org/software/coreutils/cat>
or available locally via: info '(coreutils) cat invocation'
"#;
const CAT_LONG: [&[u8]; 9] = [
    b"number-nonblank", b"number", b"squeeze-blank",
    b"show-nonprinting", b"show-ends", b"show-tabs", b"show-all",
    b"help", b"version",
];

#[derive(Clone, Copy, Default)]
struct CatOpts {
    number: bool,
    number_nonblank: bool,
    show_ends: bool,
    squeeze: bool,
    show_tabs: bool,
    show_nonprint: bool,
}

struct CatBuf<'a> {
    out: &'a mut dyn Sink,
    buf: [u8; 1024],
    n: usize,
}

impl<'a> CatBuf<'a> {
    fn put(&mut self, b: u8) {
        if self.n == self.buf.len() {
            self.flush();
        }
        self.buf[self.n] = b;
        self.n += 1;
    }
    fn flush(&mut self) {
        if self.n > 0 {
            self.out.write(&self.buf[..self.n]);
            self.n = 0;
        }
    }
}

fn cat_emit_num(w: &mut CatBuf, n: u64) {
    let mut d = [0u8; 24];
    let mut len = 0usize;
    let mut v = n;
    loop {
        d[len] = b'0' + (v % 10) as u8;
        len += 1;
        v /= 10;
        if v == 0 || len == d.len() {
            break;
        }
    }
    let mut pad = if len < 6 { 6 - len } else { 0 };
    while pad > 0 {
        w.put(b' ');
        pad -= 1;
    }
    while len > 0 {
        len -= 1;
        w.put(d[len]);
    }
    w.put(b'\t');
}

fn cat_nonprint(w: &mut CatBuf, b: u8) {
    let mut c = b;
    if c >= 0x80 {
        w.put(b'M');
        w.put(b'-');
        c -= 0x80;
    }
    if c < 0x20 {
        w.put(b'^');
        w.put(c + 0x40);
    } else if c == 0x7f {
        w.put(b'^');
        w.put(b'?');
    } else {
        w.put(c);
    }
}

struct CatState {
    at_bol: bool,
    last_blank: bool,
    line: u64,
}

fn cat_process(data: &[u8], opts: &CatOpts, st: &mut CatState, w: &mut CatBuf) {
    for &b in data {
        if b == b'\n' {
            if st.at_bol {
                /* -s: a run of blank lines collapses to one. */
                if opts.squeeze && st.last_blank {
                    continue;
                }
                if opts.number && !opts.number_nonblank {
                    cat_emit_num(w, st.line);
                    st.line = st.line.wrapping_add(1);
                }
                if opts.show_ends {
                    w.put(b'$');
                }
                w.put(b'\n');
                st.last_blank = true;
            } else {
                if opts.show_ends {
                    w.put(b'$');
                }
                w.put(b'\n');
                st.at_bol = true;
                st.last_blank = false;
            }
            continue;
        }
        if st.at_bol {
            /* -b wins over -n regardless of option order (GNU behavior). */
            if opts.number || opts.number_nonblank {
                cat_emit_num(w, st.line);
                st.line = st.line.wrapping_add(1);
            }
            st.at_bol = false;
            st.last_blank = false;
        }
        if b == b'\t' {
            if opts.show_tabs {
                w.put(b'^');
                w.put(b'I');
            } else {
                w.put(b'\t');
            }
        } else if opts.show_nonprint && (b < 0x20 || b >= 0x7f) {
            cat_nonprint(w, b);
        } else {
            w.put(b);
        }
    }
}

fn cmd_cat(shell: &mut Shell, cmd: &Cmd, stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut opts = CatOpts::default();
    let mut operands: [&[u8]; MAX_ARGS] = [b""; MAX_ARGS];
    let mut nops = 0usize;
    let mut end_opts = false;
    let mut status = 0;
    let mut k = 1usize;
    while k < cmd.argc {
        let a = cmd.argv[k];
        if end_opts || a.len() < 2 || a[0] != b'-' {
            if nops < MAX_ARGS {
                operands[nops] = a;
                nops += 1;
            }
            k += 1;
            continue;
        }
        if a == b"--" {
            end_opts = true;
            k += 1;
            continue;
        }
        if a[1] == b'-' {
            let body = &a[2..];
            let mut eq_at = None;
            let mut q = 0usize;
            while q < body.len() {
                if body[q] == b'=' {
                    eq_at = Some(q);
                    break;
                }
                q += 1;
            }
            let raw = match eq_at { Some(q) => &body[..q], None => body };
            let eq = eq_at.is_some();
            let mut name: &[u8] = b"";
            let mut nmatch = 0usize;
            let mut exact = false;
            for cand in CAT_LONG.iter() {
                if *cand == raw {
                    name = cand;
                    exact = true;
                    break;
                }
                if cand.starts_with(raw) {
                    if nmatch == 0 {
                        name = cand;
                    }
                    nmatch += 1;
                }
            }
            if !exact && nmatch == 0 {
                puts(out, "cat: unrecognized option '");
                out.write(a);
                puts(out, "'\n");
                puts(out, "Try 'cat --help' for more information.\n");
                return 1;
            }
            if !exact && nmatch > 1 {
                puts(out, "cat: option '");
                out.write(a);
                puts(out, "' is ambiguous; possibilities:");
                for cand in CAT_LONG.iter() {
                    if cand.starts_with(raw) {
                        puts(out, " '--");
                        out.write(cand);
                        puts(out, "'");
                    }
                }
                puts(out, "\nTry 'cat --help' for more information.\n");
                return 1;
            }
            if eq {
                puts(out, "cat: option '--");
                out.write(name);
                puts(out, "' doesn't allow an argument\nTry 'cat --help' for more information.\n");
                return 1;
            }
            match name {
                b"show-all" => {
                    opts.show_nonprint = true;
                    opts.show_ends = true;
                    opts.show_tabs = true;
                }
                b"show-nonprinting" => opts.show_nonprint = true,
                b"show-ends" => opts.show_ends = true,
                b"show-tabs" => opts.show_tabs = true,
                b"number" => opts.number = true,
                b"number-nonblank" => opts.number_nonblank = true,
                b"squeeze-blank" => opts.squeeze = true,
                b"help" => { out.write(CAT_HELP.as_bytes()); return 0; }
                b"version" => { puts(out, "cat (Novus OS nsh) 1.0\n"); return 0; }
                _ => {}
            }
            k += 1;
            continue;
        }
        let mut j = 1usize;
        while j < a.len() {
            match a[j] {
                b'A' => {
                    opts.show_nonprint = true;
                    opts.show_ends = true;
                    opts.show_tabs = true;
                }
                b'b' => opts.number_nonblank = true,
                b'e' => {
                    opts.show_nonprint = true;
                    opts.show_ends = true;
                }
                b'E' => opts.show_ends = true,
                b'n' => opts.number = true,
                b's' => opts.squeeze = true,
                b't' => {
                    opts.show_nonprint = true;
                    opts.show_tabs = true;
                }
                b'T' => opts.show_tabs = true,
                b'u' => {}
                b'v' => opts.show_nonprint = true,
                bad => {
                    puts(out, "cat: invalid option -- '");
                    putc(out, bad);
                    puts(out, "'\nTry 'cat --help' for more information.\n");
                    return 1;
                }
            }
            j += 1;
        }
        k += 1;
    }
    let mut st = CatState { at_bol: true, last_blank: false, line: 1 };
    let mut w = CatBuf { out, buf: [0u8; 1024], n: 0 };
    let read_stdin = |stdin: &mut Stdin, st: &mut CatState, w: &mut CatBuf| {
        let mut buf = [0u8; fs::IO_MAX];
        loop {
            let r = stdin.read(&mut buf);
            if r == 0 {
                break;
            }
            cat_process(&buf[..r], &opts, st, w);
        }
    };
    if nops == 0 {
        read_stdin(stdin, &mut st, &mut w);
        w.flush();
        return 0;
    }
    for oi in 0..nops {
        let a = operands[oi];
        if a == b"-" {
            read_stdin(stdin, &mut st, &mut w);
            continue;
        }
        /* An empty pathname is not the current directory. abs_path("") folds
         * to cwd, which made `cat ''` report "is a directory" and `stat ''`
         * print the cwd metadata with status 0. POSIX empty paths do not
         * name any file. */
        if a.is_empty() {
            w.flush();
            puts(w.out, "cat: '': No such file or directory\n");
            status = 1;
            continue;
        }
        let mut absp = [0u8; PATH_MAX];
        let an = shell.abs_path(a, &mut absp);
        let ap = to_str(&absp[..an]);
        /* Stream instead of handing the whole file to one 4 KiB buffer. A
         * directory opens fine on this VFS, so ask stat first. */
        if let Some(stt) = fs::stat(ap) {
            if stt.mode == fs::MODE_DIR {
                w.flush();
                puts(w.out, "cat: ");
                putb(w.out, a);
                puts(w.out, ": Is a directory\n");
                status = 1;
                continue;
            }
        }
        let fd = match fs::open(ap, false) {
            Some(f) => f,
            None => {
                w.flush();
                puts(w.out, "cat: ");
                putb(w.out, a);
                puts(w.out, ": No such file or directory\n");
                status = 1;
                continue;
            }
        };
        let mut buf = [0u8; fs::IO_MAX];
        loop {
            let r = fs::read(fd, &mut buf);
            if r < 0 {
                fs::close(fd);
                w.flush();
                puts(w.out, "cat: ");
                putb(w.out, a);
                puts(w.out, ": read error\n");
                status = 1;
                break;
            }
            if r == 0 {
                break;
            }
            cat_process(&buf[..r as usize], &opts, &mut st, &mut w);
        }
        fs::close(fd);
    }
    w.flush();
    status
}

/* Write one `echo -e` argument, interpreting the backslash escapes bash's
 * builtin understands. Returns true when `\c` was seen: that stops everything,
 * including the trailing newline, exactly like bash.
 *
 * Unknown escapes are copied through with their backslash (`\q` stays `\q`),
 * because a path or a regular expression on the command line must survive
 * `echo -e` unchanged - bash does the same and scripts rely on it. */
/// Emit one Unicode scalar value as UTF-8 (`\uHHHH` / `\UHHHHHHHH` in
/// `echo -e`). The caller has already checked the range.
fn put_utf8(out: &mut dyn Sink, cp: u32) {
    if cp < 0x80 {
        putc(out, cp as u8);
    } else if cp < 0x800 {
        putc(out, 0xC0 | (cp >> 6) as u8);
        putc(out, 0x80 | (cp & 0x3F) as u8);
    } else if cp < 0x10000 {
        putc(out, 0xE0 | (cp >> 12) as u8);
        putc(out, 0x80 | ((cp >> 6) & 0x3F) as u8);
        putc(out, 0x80 | (cp & 0x3F) as u8);
    } else {
        putc(out, 0xF0 | (cp >> 18) as u8);
        putc(out, 0x80 | ((cp >> 12) & 0x3F) as u8);
        putc(out, 0x80 | ((cp >> 6) & 0x3F) as u8);
        putc(out, 0x80 | (cp & 0x3F) as u8);
    }
}

fn echo_escaped(out: &mut dyn Sink, a: &[u8]) -> bool {
    let mut i = 0usize;
    while i < a.len() {
        if a[i] != b'\\' || i + 1 >= a.len() {
            putc(out, a[i]);
            i += 1;
            continue;
        }
        let c = a[i + 1];
        i += 2;
        match c {
            b'n' => putc(out, b'\n'),
            b't' => putc(out, b'\t'),
            b'r' => putc(out, b'\r'),
            b'a' => putc(out, 0x07),
            b'b' => putc(out, 0x08),
            b'e' => putc(out, 0x1b),
            b'f' => putc(out, 0x0c),
            b'v' => putc(out, 0x0b),
            b'\\' => putc(out, b'\\'),
            b'c' => return true,
            /* `\xHH`: one or two hex digits, as in bash. `\x41` is `A` and a
             * `\x` with no hex digit after it stays the two literal bytes.
             * Before this `\x41` came out as `\x41`, so scripts that built a
             * character or an ANSI sequence with `echo -e "\x1b[1m"` printed
             * the escape text instead of the sequence. */
            b'x' => {
                let mut val: u32 = 0;
                let mut digits = 0;
                while digits < 2 && i < a.len() {
                    let d = match a[i] {
                        b'0'..=b'9' => (a[i] - b'0') as u32,
                        b'a'..=b'f' => (a[i] - b'a') as u32 + 10,
                        b'A'..=b'F' => (a[i] - b'A') as u32 + 10,
                        _ => break,
                    };
                    val = val * 16 + d;
                    i += 1;
                    digits += 1;
                }
                if digits == 0 {
                    putc(out, b'\\');
                    putc(out, b'x');
                } else {
                    putc(out, (val & 0xff) as u8);
                }
            }
            /* `\uHHHH` and `\UHHHHHHHH`: one to four / one to eight hex
             * digits naming a Unicode code point, written as UTF-8. bash and
             * GNU echo both take these, and scripts use `\u4e2d` for CJK text
             * or `\u2500` for box drawing; nsh printed the escape text. A
             * code point above U+10FFFF or in the surrogate range becomes
             * U+FFFD instead of an invalid UTF-8 byte sequence, and no hex
             * digit at all leaves the two bytes `\u` / `\U` literal. */
            b'u' | b'U' => {
                let maxd = if c == b'u' { 4 } else { 8 };
                let mut val: u32 = 0;
                let mut digits = 0;
                while digits < maxd && i < a.len() {
                    let d = match a[i] {
                        b'0'..=b'9' => (a[i] - b'0') as u32,
                        b'a'..=b'f' => (a[i] - b'a') as u32 + 10,
                        b'A'..=b'F' => (a[i] - b'A') as u32 + 10,
                        _ => break,
                    };
                    val = (val << 4) | d;
                    i += 1;
                    digits += 1;
                }
                if digits == 0 {
                    putc(out, b'\\');
                    putc(out, c);
                } else if val > 0x10FFFF || (val >= 0xD800 && val <= 0xDFFF) {
                    put_utf8(out, 0xFFFD);
                } else {
                    put_utf8(out, val);
                }
            }
            /* `\0NNN`: up to three octal digits after the zero, as in bash.
             * No digits at all still emits the NUL byte. */
            b'0' => {
                let mut val: u32 = 0;
                let mut digits = 0;
                while digits < 3 && i < a.len() && (b'0'..=b'7').contains(&a[i]) {
                    val = val * 8 + (a[i] - b'0') as u32;
                    i += 1;
                    digits += 1;
                }
                putc(out, (val & 0xff) as u8);
            }
            _ => {
                putc(out, b'\\');
                putc(out, c);
            }
        }
    }
    false
}

fn cmd_echo(_shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    /* Leading flags only, as in every POSIX shell. `--` is not an option
     * terminator here: bash and GNU echo only recognise flags made solely of
     * the letters n/e/E, so `echo --` prints `--` while `--` after a first
     * operand is ordinary text too. The flag used to be recognised anywhere
     * in the argument list, so `echo a -n` printed "a" with no newline and
     * silently lost the "-n": redirected into a file it welded itself onto
     * the previous line, and `echo done $x -n` looked like it had printed
     * "-n". Any later `-n` is ordinary text now, exactly like `echo a -n`.
     *
     * `-e` and bundled forms (`-ne`, `-en`) were missing altogether: they fell
     * into the operand list and came out as the literal text "-e", so
     * `echo -e 'a\tb'` printed the two characters backslash-t and every script
     * that used a tab or a newline in a message got the raw escape instead.
     * An unknown letter after the dash is still ordinary text, not a silent
     * flag, so `echo -x` keeps printing "-x".
     *
     * `-E` is the switch that turns escapes back off (GNU echo and the bash
     * builtin both take it, and scripts write `echo -E` precisely to print a
     * backslash as-is); it was rejected as an unknown letter and printed
     * literally, so `echo -E 'a\tb'` came out as `-E a\tb`. Flags apply left
     * to right, so `-eE` is off and `-Ee` is on. */
    let mut start = 1;
    let mut nflag = false;
    let mut eflag = false;
    while start < cmd.argc && cmd.argv[start].len() > 1 && cmd.argv[start][0] == b'-' {
        let a = cmd.argv[start];
        let mut ok = true;
        for &f in &a[1..] {
            match f {
                b'n' => nflag = true,
                b'e' => eflag = true,
                b'E' => eflag = false,
                _ => {
                    ok = false;
                    break;
                }
            }
        }
        if !ok {
            break;
        }
        start += 1;
    }
    let mut first = true;
    let mut stop = false;
    for k in start..cmd.argc {
        let a = cmd.argv[k];
        if !first {
            putc(out, b' ');
        }
        if eflag {
            stop = echo_escaped(out, a);
        } else {
            putb(out, a);
        }
        first = false;
        if stop {
            /* `\c` suppresses the rest of the line and the newline too. */
            return 0;
        }
    }
    if !nflag {
        putc(out, b'\n');
    }
    0
}

/* ---- printf ------------------------------------------------------------ */

/// Upper bound for a literal or `*` field width/precision in `printf`.
/// The formatter streams padding in 32-byte chunks, so this is only a guard
/// against runaway output (e.g. `%999999999999d`) rather than a buffer limit.
const PF_FIELD_LIMIT: usize = 1_000_000;

/// Write `n` copies of `c` to `out`.
fn put_n(out: &mut dyn Sink, c: u8, mut n: usize) {
    let mut buf = [0u8; 32];
    for b in buf.iter_mut() {
        *b = c;
    }
    while n > 0 {
        let k = n.min(buf.len());
        out.write(&buf[..k]);
        n -= k;
    }
}

/// Emit `prefix` + `body` padded to `width` columns: spaces on the left (or
/// right when `left`), or zeros between the prefix (sign, `0x`) and the body
/// when the `0` flag is active.
fn put_padded(out: &mut dyn Sink, prefix: &[u8], body: &[u8], width: usize, left: bool, zero: bool) {
    let total = prefix.len() + body.len();
    let pad = if width > total { width - total } else { 0 };
    if left {
        out.write(prefix);
        out.write(body);
        put_n(out, b' ', pad);
    } else if zero {
        out.write(prefix);
        put_n(out, b'0', pad);
        out.write(body);
    } else {
        put_n(out, b' ', pad);
        out.write(prefix);
        out.write(body);
    }
}

/// Read up to `max` hex digits from `a[*i..]`, returning `(value, count)`.
fn pf_hex(a: &[u8], i: &mut usize, max: usize) -> (u32, usize) {
    let mut val = 0u32;
    let mut n = 0usize;
    while n < max && *i < a.len() {
        let d = match a[*i] {
            b'0'..=b'9' => (a[*i] - b'0') as u32,
            b'a'..=b'f' => (a[*i] - b'a') as u32 + 10,
            b'A'..=b'F' => (a[*i] - b'A') as u32 + 10,
            _ => break,
        };
        val = val * 16 + d;
        *i += 1;
        n += 1;
    }
    (val, n)
}

/// `\uHHHH` / `\UHHHHHHHH` (one to four / one to eight hex digits) written as
/// UTF-8; no digit at all leaves `\u` / `\U` literal, and a value past
/// U+10FFFF or in the surrogate range becomes U+FFFD.
fn pf_unicode(out: &mut dyn Sink, a: &[u8], i: &mut usize, c: u8) {
    let maxd = if c == b'u' { 4 } else { 8 };
    let (val, n) = pf_hex(a, i, maxd);
    if n == 0 {
        /* bash warns but keeps the two-character escape literal. */
        eputs(out, "printf: missing unicode digit for \\");
        eputc(out, c);
        eputs(out, "\n");
        putc(out, b'\\');
        putc(out, c);
    } else if val > 0x10FFFF || (val >= 0xD800 && val <= 0xDFFF) {
        put_utf8(out, 0xFFFD);
    } else {
        put_utf8(out, val);
    }
}

/// Octal escape: `first` is the first octal digit, up to `extra` more are
/// consumed; the low byte is emitted.
fn pf_octal(out: &mut dyn Sink, a: &[u8], i: &mut usize, first: u8, extra: usize) {
    let mut val = (first - b'0') as u32;
    let mut n = 0usize;
    while n < extra && *i < a.len() && (b'0'..=b'7').contains(&a[*i]) {
        val = val * 8 + (a[*i] - b'0') as u32;
        *i += 1;
        n += 1;
    }
    putc(out, (val & 0xff) as u8);
}

/// One backslash escape inside a `printf` format string (`*i` points at the
/// byte after the backslash). Unknown escapes stay literal - `\c` in a format
/// prints `\c`, as bash does; only a `%b` argument treats `\c` as "stop".
fn fmt_escape(out: &mut dyn Sink, f: &[u8], i: &mut usize) {
    let c = f[*i];
    *i += 1;
    match c {
        b'n' => putc(out, b'\n'),
        b't' => putc(out, b'\t'),
        b'r' => putc(out, b'\r'),
        b'a' => putc(out, 0x07),
        b'b' => putc(out, 0x08),
        b'e' | b'E' => putc(out, 0x1b),
        b'f' => putc(out, 0x0c),
        b'v' => putc(out, 0x0b),
        b'\\' => putc(out, b'\\'),
        b'"' => putc(out, b'"'),
        b'\'' => putc(out, b'\''),
        b'x' => {
            let (val, n) = pf_hex(f, i, 2);
            if n == 0 {
                eputs(out, "printf: missing hex digit for \\x\n");
                putc(out, b'\\');
                putc(out, b'x');
            } else {
                putc(out, (val & 0xff) as u8);
            }
        }
        b'u' | b'U' => pf_unicode(out, f, i, c),
        b'0'..=b'7' => pf_octal(out, f, i, c, 2),
        _ => {
            putc(out, b'\\');
            putc(out, c);
        }
    }
}

/// One backslash escape of a `%b` argument (`*i` points at the byte after the
/// backslash). Returns true when `\c` asks for all output to stop. Unlike the
/// format string, `%b` accepts `\0NNN` (up to three octal digits after the
/// leading zero) as well as `\NNN`.
fn b_escape(out: &mut dyn Sink, a: &[u8], i: &mut usize) -> bool {
    let c = a[*i];
    *i += 1;
    match c {
        b'n' => putc(out, b'\n'),
        b't' => putc(out, b'\t'),
        b'r' => putc(out, b'\r'),
        b'a' => putc(out, 0x07),
        b'b' => putc(out, 0x08),
        b'e' | b'E' => putc(out, 0x1b),
        b'f' => putc(out, 0x0c),
        b'v' => putc(out, 0x0b),
        b'\\' => putc(out, b'\\'),
        b'"' => putc(out, b'"'),
        b'\'' => putc(out, b'\''),
        b'c' => return true,
        b'0' => pf_octal(out, a, i, b'0', 3),
        b'1'..=b'7' => pf_octal(out, a, i, c, 2),
        b'x' => {
            let (val, n) = pf_hex(a, i, 2);
            if n == 0 {
                eputs(out, "printf: missing hex digit for \\x\n");
                putc(out, b'\\');
                putc(out, b'x');
            } else {
                putc(out, (val & 0xff) as u8);
            }
        }
        b'u' | b'U' => pf_unicode(out, a, i, c),
        _ => {
            putc(out, b'\\');
            putc(out, c);
        }
    }
    false
}

/// Trim ASCII whitespace from both ends of `b`.
fn pf_trim(b: &[u8]) -> &[u8] {
    let mut a = 0usize;
    let mut e = b.len();
    while a < e && (b[a] == b' ' || b[a] == b'\t' || b[a] == b'\n' || b[a] == b'\r') {
        a += 1;
    }
    while e > a && (b[e - 1] == b' ' || b[e - 1] == b'\t' || b[e - 1] == b'\n' || b[e - 1] == b'\r') {
        e -= 1;
    }
    &b[a..e]
}

/// A numeric `printf` operand: sign plus 64-bit magnitude (so `-1` under
/// `%u` has its two's-complement value, and `-9223372036854775808` fits).
struct PfNum {
    neg: bool,
    mag: u64,
    overflow: bool,
}

/// Parse a numeric operand of `printf`: optional blanks and sign, `0x` hex,
/// leading-`0` octal or decimal, or a leading `'` / `"` naming a character
/// (`'A` is 65). A bad byte after a valid prefix keeps the prefix and reports
/// `invalid number` with status 1, the way bash prints 12 for `12abc`.
fn pf_num(arg: Option<&[u8]>, out: &mut dyn Sink, status: &mut i32) -> PfNum {
    let zero = PfNum { neg: false, mag: 0, overflow: false };
    /* A missing argument is zero without a complaint (`printf '%d %d\n' 1`
     * prints `1 0`); an argument that is present but empty or not a number
     * is reported as invalid, as bash does (`printf '%d' ''`). */
    let arg = match arg {
        Some(a) => a,
        None => return zero,
    };
    if arg.is_empty() {
        return zero;
    }
    let s = pf_trim(arg);
    if s.is_empty() {
        eputs(out, "printf: ");
        eputb(out, arg);
        eputs(out, ": invalid number\n");
        *status = 1;
        return zero;
    }
    if s[0] == b'\'' || s[0] == b'"' {
        let mag = if s.len() > 1 { s[1] as u64 } else { 0 };
        return PfNum { neg: false, mag, overflow: false };
    }
    let mut i = 0usize;
    let mut neg = false;
    if s[i] == b'-' {
        neg = true;
        i += 1;
    } else if s[i] == b'+' {
        i += 1;
    }
    let mut base: u32 = 10;
    if i + 1 < s.len() && s[i] == b'0' && (s[i + 1] == b'x' || s[i + 1] == b'X') {
        base = 16;
        i += 2;
    } else if i < s.len() && s[i] == b'0' && i + 1 < s.len() {
        base = 8;
    }
    let mut mag: u64 = 0;
    let mut digits = 0usize;
    let mut bad = false;
    let mut overflow = false;
    while i < s.len() {
        let d = match s[i] {
            b'0'..=b'9' => (s[i] - b'0') as u32,
            b'a'..=b'f' if base == 16 => (s[i] - b'a') as u32 + 10,
            b'A'..=b'F' if base == 16 => (s[i] - b'A') as u32 + 10,
            _ => {
                bad = true;
                break;
            }
        };
        if d >= base {
            bad = true;
            break;
        }
        match mag.checked_mul(base as u64).and_then(|v| v.checked_add(d as u64)) {
            Some(v) => mag = v,
            None => {
                overflow = true;
                mag = u64::MAX;
            }
        }
        digits += 1;
        i += 1;
    }
    if bad || digits == 0 {
        /* GNU distinguishes a malformed base-0 literal by the spelling of
         * the operand itself: `0x...` is invalid hex, a leading zero followed
         * by a digit is invalid octal, and signs/blanks use the generic
         * message (`-0x1g` and `' 08'` are both "invalid number"). */
        let what = if arg.len() >= 2 && arg[0] == b'0' && arg[1] == b'x' {
            ": invalid hex number\n"
        } else if arg.len() >= 2 && arg[0] == b'0' && arg[1].is_ascii_digit() {
            ": invalid octal number\n"
        } else {
            ": invalid number\n"
        };
        eputs(out, "printf: ");
        eputb(out, arg);
        eputs(out, what);
        *status = 1;
        return PfNum { neg, mag: if digits == 0 { 0 } else { mag }, overflow };
    }
    if overflow {
        eputs(out, "printf: ");
        eputb(out, arg);
        eputs(out, ": Numerical result out of range\n");
        *status = 1;
    }
    PfNum { neg, mag, overflow }
}

fn pf_signed(n: &PfNum) -> i64 {
    if n.neg {
        n.mag.wrapping_neg() as i64
    } else if n.mag > i64::MAX as u64 {
        i64::MAX
    } else {
        n.mag as i64
    }
}

fn pf_unsigned(n: &PfNum) -> u64 {
    if n.neg {
        n.mag.wrapping_neg()
    } else {
        n.mag
    }
}

/// Parsed floating operand. `Num` is `(-1)^neg * mant * 10^exp10` in
/// integer arithmetic (the decimal path used by `%f`/`%e`/`%g`);
/// `Inf`/`Nan` keep the sign so `-inf`/`-nan` print with their sign.
#[derive(Clone, Copy)]
pub(super) enum PfFloat {
    Num(bool, u128, i32),
    Inf(bool),
    Nan(bool),
}

fn pf_hex_digit(c: u8) -> Option<u8> {
    match c {
        b'0'..=b'9' => Some(c - b'0'),
        b'a'..=b'f' => Some(c - b'a' + 10),
        b'A'..=b'F' => Some(c - b'A' + 10),
        _ => None,
    }
}

/// Parse an operand of `%f`/`%e`/`%g` the way C's `strtod` (and bash's
/// `printf`, which uses long double) does. Leading blanks and a sign are
/// followed by:
/// - `inf` / `infinity` and `nan` / `nan(...)`, case-insensitive;
/// - a hexadecimal float `0x...`/`0X...` with an optional fraction and an
///   optional valid `p±N` binary exponent, converted exactly to
///   `mant * 10^exp10` (digits beyond 38 significant decimals are rounded,
///   and the long double exponent limits 2^16384 / 2^-16445 turn into
///   `Inf` / zero);
/// - a decimal number with an optional fraction and `e±N` exponent.
/// Like `strtod`, parsing stops at the first byte that cannot continue the
/// number: `1.5x` yields 1.5 with `trailing = true`, `1e` yields 1, and
/// `0x1p` yields 1 (dangling exponent marker left as trailing). `None`
/// means there were no digits at all, so the caller reports the operand as
/// invalid and formats zero.
pub(super) fn pf_float_parse(arg: Option<&[u8]>) -> Option<(PfFloat, bool)> {
    let arg = arg?;
    let mut i = 0usize;
    while i < arg.len()
        && (arg[i] == b' ' || arg[i] == b'\t' || arg[i] == b'\n' || arg[i] == b'\r'
            || arg[i] == 0x0b || arg[i] == 0x0c)
    {
        i += 1;
    }
    if i >= arg.len() {
        return None;
    }
    let mut neg = false;
    if arg[i] == b'-' {
        neg = true;
        i += 1;
    } else if arg[i] == b'+' {
        i += 1;
    }
    if i >= arg.len() {
        return None;
    }
    /* inf / infinity and nan / nan(chars): strtod ignores case. `infinity`
     * only consumes the suffix when all five bytes are there; a lone `inf`
     * leaves whatever follows as trailing garbage. `nan(...)` consumes up to
     * the closing parenthesis only when one exists (`nan(` leaves `(`). */
    if arg.len() - i >= 3 && arg[i..i + 3].eq_ignore_ascii_case(b"inf") {
        i += 3;
        if arg.len() - i >= 5 && arg[i..i + 5].eq_ignore_ascii_case(b"inity") {
            i += 5;
        }
        return Some((PfFloat::Inf(neg), i != arg.len()));
    }
    if arg.len() - i >= 3 && arg[i..i + 3].eq_ignore_ascii_case(b"nan") {
        i += 3;
        if i < arg.len() && arg[i] == b'(' {
            if let Some(rel) = arg[i + 1..].iter().position(|&c| c == b')') {
                i = i + 1 + rel + 1;
            }
        }
        return Some((PfFloat::Nan(neg), i != arg.len()));
    }
    /* Hexadecimal float: only take this path when at least one hex digit
     * follows `0x`/`0X` (before or after one dot). Otherwise fall through to
     * the decimal parser, which reads the leading `0` and leaves `x...` as
     * trailing garbage, matching strtod's fallback (`0x` -> 0, `0xg` -> 0)
     * while the error text still says invalid hex for a raw `0x` prefix. */
    if i + 1 < arg.len() && arg[i] == b'0' && (arg[i + 1] == b'x' || arg[i + 1] == b'X') {
        let mut j = i + 2;
        let mut h: u128 = 0;
        let mut ndig = 0usize;
        let mut frac = 0i32;
        let mut dot = false;
        let mut overflow = false;
        while j < arg.len() {
            if let Some(d) = pf_hex_digit(arg[j]) {
                match h.checked_mul(16).and_then(|v| v.checked_add(d as u128)) {
                    Some(v) => h = v,
                    None => overflow = true,
                }
                ndig += 1;
                if dot {
                    frac += 1;
                }
                j += 1;
            } else if arg[j] == b'.' && !dot {
                dot = true;
                j += 1;
            } else {
                break;
            }
        }
        if ndig > 0 {
            if overflow {
                return None;
            }
            let mut exp2: i64 = 0;
            if j < arg.len() && (arg[j] == b'p' || arg[j] == b'P') {
                let mut q = j + 1;
                let mut eneg = false;
                if q < arg.len() && (arg[q] == b'+' || arg[q] == b'-') {
                    eneg = arg[q] == b'-';
                    q += 1;
                }
                let dstart = q;
                let mut ev: i64 = 0;
                while q < arg.len() && arg[q].is_ascii_digit() {
                    ev = ev.saturating_mul(10).saturating_add((arg[q] - b'0') as i64);
                    if ev > 1000000 {
                        ev = 1000000;
                    }
                    q += 1;
                }
                /* A `p` with no digits is trailing garbage (`0x1p` is 1.0). */
                if q > dstart {
                    exp2 = if eneg { -ev } else { ev };
                    j = q;
                }
            }
            let trailing = j != arg.len();
            if h == 0 {
                return Some((PfFloat::Num(neg, 0, 0), trailing));
            }
            let mut shift = exp2.saturating_sub(4i64 * frac as i64);
            /* Factor out powers of two first so the decimal mantissa stays
             * small (0x1.8p1 -> 3 exactly, not 24*5^3*10^-3). */
            while shift < 0 && (h & 1) == 0 {
                h >>= 1;
                shift += 1;
            }
            /* Normalise to mantissa * 10^exp10. Each bit step either fits
             * exactly or drops one least-significant decimal digit before
             * continuing, keeping ~38 significant digits so %f/%e/%g (which
             * cap precision at 18) still round correctly. */
            let mut m = h;
            let mut exp10: i32 = 0;
            if shift >= 0 {
                if shift + (127 - m.leading_zeros() as i64) >= 16384 {
                    return Some((PfFloat::Inf(neg), trailing));
                }
                let mut steps = shift;
                while steps > 0 {
                    match m.checked_mul(2) {
                        Some(v) => m = v,
                        None => {
                            let rem = m % 10;
                            m = m / 10 + if rem >= 5 { 1 } else { 0 };
                            exp10 += 1;
                            m = m.saturating_mul(2);
                        }
                    }
                    steps -= 1;
                }
            } else {
                if shift + (127 - m.leading_zeros() as i64) < -16445 {
                    return Some((PfFloat::Num(neg, 0, 0), trailing));
                }
                let mut steps = (-shift) as u64;
                while steps > 0 {
                    match m.checked_mul(5) {
                        Some(v) => {
                            m = v;
                            exp10 -= 1;
                        }
                        None => {
                            let rem = m % 10;
                            m = m / 10 + if rem >= 5 { 1 } else { 0 };
                            exp10 += 1;
                            m = m.saturating_mul(5);
                            exp10 -= 1;
                        }
                    }
                    steps -= 1;
                }
            }
            return Some((PfFloat::Num(neg, m, exp10), trailing));
        }
    }
    let mut mant: u128 = 0;
    let mut ndig = 0usize;
    let mut frac = 0i32;
    let mut dot = false;
    while i < arg.len() {
        let c = arg[i];
        if c.is_ascii_digit() {
            mant = mant.checked_mul(10)?.checked_add((c - b'0') as u128)?;
            ndig += 1;
            if dot {
                frac += 1;
            }
            i += 1;
        } else if c == b'.' && !dot {
            dot = true;
            i += 1;
        } else {
            break;
        }
    }
    if ndig == 0 {
        return None;
    }
    let mut exp10: i32 = 0;
    if i < arg.len() && (arg[i] == b'e' || arg[i] == b'E') {
        let mut j = i + 1;
        let mut eneg = false;
        if j < arg.len() && (arg[j] == b'+' || arg[j] == b'-') {
            eneg = arg[j] == b'-';
            j += 1;
        }
        let dstart = j;
        let mut ev: i32 = 0;
        while j < arg.len() && arg[j].is_ascii_digit() {
            ev = ev.saturating_mul(10).saturating_add((arg[j] - b'0') as i32);
            if ev > 100000 {
                ev = 100000;
            }
            j += 1;
        }
        /* Only consume the exponent when at least one digit followed it;
         * otherwise `e`/`e+` is trailing garbage and the mantissa stands. */
        if j > dstart {
            exp10 = if eneg { -ev } else { ev };
            i = j;
        }
    }
    Some((PfFloat::Num(neg, mant, exp10 - frac), i != arg.len()))
}

/// Parse a floating conversion operand (`%f`/`%e`/`%g`): a missing argument
/// is zero, no leading number reports `invalid number` and formats zero,
/// and a valid numeric prefix with trailing bytes (`1.5x`) formats that
/// prefix while still reporting the error and status 1, matching bash's C
/// printf. Bash says `invalid hex number` only when the operand's first two
/// bytes are literally lowercase `0x`; `-0x`, ` 0x1p` and `0X1p` report
/// `invalid number` instead, because the check looks at the raw operand
/// before strtod skips spaces and signs.
fn pf_float_arg(out: &mut dyn Sink, arg: Option<&[u8]>, status: &mut i32) -> PfFloat {
    match arg {
        /* Missing or empty argument: zero with no error (`printf '%f %f' 1.5`,
         * `printf '%f' ''`). A blank-only operand still reports invalid. */
        None => PfFloat::Num(false, 0u128, 0i32),
        Some(a) if a.is_empty() => PfFloat::Num(false, 0u128, 0i32),
        Some(a) => {
            let (val, trailing) = match pf_float_parse(Some(a)) {
                Some(v) => v,
                None => {
                    eputs(out, "printf: ");
                    eputb(out, a);
                    if a.starts_with(b"0x") {
                        eputs(out, ": invalid hex number\n");
                    } else {
                        eputs(out, ": invalid number\n");
                    }
                    *status = 1;
                    return PfFloat::Num(false, 0u128, 0i32);
                }
            };
            if trailing {
                eputs(out, "printf: ");
                eputb(out, a);
                if a.starts_with(b"0x") {
                    eputs(out, ": invalid hex number\n");
                } else {
                    eputs(out, ": invalid number\n");
                }
                *status = 1;
            }
            val
        }
    }
}

/// Emit `inf`/`nan` (uppercase for `%F`/`%E`/`%G`) with sign, field width
/// and left justification. C printf ignores precision and the `0` flag for
/// non-finite values, so padding is always spaces.
fn pf_nonfinite(
    out: &mut dyn Sink,
    neg: bool,
    nan: bool,
    upper: bool,
    plus: bool,
    space: bool,
    width: usize,
    left: bool,
) {
    let word: &[u8] = match (nan, upper) {
        (false, false) => b"inf",
        (false, true) => b"INF",
        (true, false) => b"nan",
        (true, true) => b"NAN",
    };
    let (prefix, plen) = pf_sign_prefix(neg, plus, space);
    put_padded(out, &prefix[..plen], word, width, left, false);
}

/// Round `mant * 10^exp10` to `keep` significant decimal digits and return
/// the digits in normalised scientific order (digit 0 is the 10^exp place)
/// plus that exponent. Ties round to even, like glibc's printf. The mantissa
/// and exponent stay integer arithmetic, so no FPU support is needed.
fn pf_sci_round(mant: u128, exp10: i32, keep: usize) -> ([u8; 40], i32) {
    let mut d = [b'0'; 40];
    if mant == 0 {
        return (d, 0);
    }
    let mut rev = [0u8; 40];
    let mut n = 0usize;
    let mut v = mant;
    while v > 0 && n < rev.len() {
        rev[n] = b'0' + (v % 10) as u8;
        v /= 10;
        n += 1;
    }
    if n == 0 {
        return (d, 0);
    }
    for k in 0..n {
        d[k] = rev[n - 1 - k];
    }
    let mut exp = exp10 + (n as i32 - 1);
    let nsig = n;
    let keep = keep.clamp(1, 38);
    let mut round_up = false;
    if keep < nsig {
        let next = d[keep];
        if next > b'5' {
            round_up = true;
        } else if next == b'5' {
            let mut tail = false;
            for k in (keep + 1)..nsig {
                if d[k] != b'0' {
                    tail = true;
                    break;
                }
            }
            if tail || ((d[keep - 1] - b'0') & 1) == 1 {
                round_up = true;
            }
        }
    }
    if round_up {
        let mut i = keep;
        loop {
            if i == 0 {
                /* 999.. rounded up to 1000..: exponent steps up. */
                for b in d[1..keep].iter_mut() {
                    *b = b'0';
                }
                d[0] = b'1';
                exp += 1;
                break;
            }
            i -= 1;
            if d[i] == b'9' {
                d[i] = b'0';
            } else {
                d[i] += 1;
                break;
            }
        }
    }
    (d, exp)
}

/// Append `e+NN` / `E-NNN` (at least two exponent digits) to `body`.
fn pf_push_exp(body: &mut [u8], bl: &mut usize, exp: i32, ch: u8) {
    if *bl < body.len() {
        body[*bl] = ch;
        *bl += 1;
    }
    if *bl < body.len() {
        body[*bl] = if exp < 0 { b'-' } else { b'+' };
        *bl += 1;
    }
    let mut au: u64 = if exp < 0 { -(exp as i64) as u64 } else { exp as u64 };
    let mut tmp = [0u8; 12];
    let mut n = 0usize;
    if au == 0 {
        tmp[0] = b'0';
        n = 1;
    } else {
        while au > 0 && n < tmp.len() {
            tmp[n] = b'0' + (au % 10) as u8;
            au /= 10;
            n += 1;
        }
    }
    if n < 2 && *bl < body.len() {
        body[*bl] = b'0';
        *bl += 1;
    }
    while n > 0 {
        n -= 1;
        if *bl < body.len() {
            body[*bl] = tmp[n];
            *bl += 1;
        }
    }
}

fn pf_sign_prefix(neg: bool, plus: bool, space: bool) -> ([u8; 1], usize) {
    let mut prefix = [0u8; 1];
    let mut plen = 0usize;
    if neg {
        prefix[plen] = b'-';
        plen += 1;
    } else if plus {
        prefix[plen] = b'+';
        plen += 1;
    } else if space {
        prefix[plen] = b' ';
        plen += 1;
    }
    (prefix, plen)
}

/// Convert a non-zero value `mant * 10^exp10` into the 64-bit significand
/// and binary exponent of an x87 long double (64-bit significand), the
/// format `%a`/`%A` prints. Returns `(sig, exp2, overflow)`: normal values
/// have bit 63 of `sig` set and value `sig * 2^(exp2 - 63)`; zero is an
/// underflow (including subnormals below 2^-16445); `overflow` means the
/// magnitude reached 2^16384 (`inf`). All arithmetic stays in integers and
/// keeps ~120 significant bits while scaling by 5, so the final 64-bit
/// round-to-nearest-even agrees with glibc for operands with up to 38 digits.
fn pf_dec_to_bin(mant: u128, exp10: i32) -> (u64, i32, bool) {
    if mant == 0 {
        return (0, 0, false);
    }
    let mut sticky = false;
    let (m, scale): (u128, i64);
    if exp10 >= 0 {
        let mut mm = mant;
        let mut dropped: i64 = 0;
        let mut k = exp10;
        while k > 0 {
            while mm > u128::MAX / 5 {
                if (mm & 1) != 0 {
                    sticky = true;
                }
                mm >>= 1;
                dropped += 1;
            }
            mm *= 5;
            k -= 1;
            let top = exp10 as i64 + dropped + (128 - mm.leading_zeros()) as i64 - 1;
            if top > 16390 {
                return (0, 0, true);
            }
        }
        m = mm;
        scale = exp10 as i64 + dropped;
    } else {
        let k = -(exp10 as i64);
        let mut q = mant;
        let mut s: i64 = 0;
        let mut n = k;
        while n > 0 {
            while q != 0 && q < (1u128 << 120) {
                q <<= 1;
                s += 1;
            }
            let rem = q % 5;
            q /= 5;
            if rem != 0 {
                sticky = true;
            }
            n -= 1;
            if q != 0 {
                let top = -(s + k) + (128 - q.leading_zeros()) as i64 - 1;
                if top < -16500 {
                    return (0, 0, false);
                }
            }
        }
        m = q;
        scale = -(s + k);
    }
    let l = (128 - m.leading_zeros()) as i64;
    let mut sig: u64;
    let mut top_exp: i64;
    if l > 64 {
        let sh = (l - 64) as u32;
        sig = (m >> sh) as u64;
        let round = ((m >> (sh - 1)) & 1) != 0;
        let low = if sh > 1 {
            (m & ((1u128 << (sh - 1)) - 1)) != 0
        } else {
            false
        };
        if round && (low || sticky || (sig & 1) != 0) {
            if sig == u64::MAX {
                sig = 1u64 << 63;
                top_exp = scale + l;
            } else {
                sig += 1;
                top_exp = scale + l - 1;
            }
        } else {
            top_exp = scale + l - 1;
        }
    } else if l < 64 {
        sig = (m as u64) << (64 - l);
        top_exp = scale + l - 1;
    } else {
        sig = m as u64;
        top_exp = scale + l - 1;
    }
    if top_exp >= 16384 {
        return (0, 0, true);
    }
    /* Long double halves the precision below 2^-16382: round the
     * significand to the subnormal grid (step 2^-16445), then normalise the
     * remaining bits so `%a` prints `0x1.8p-16444` rather than the
     * `0x0.000...p-16382` form. */
    if top_exp < -16382 {
        let kk = -16382 - top_exp;
        let q: u64;
        if kk >= 64 {
            if kk == 64 {
                let low = (sig & 0x7fff_ffff_ffff_ffff) != 0;
                q = if low { 1 } else { 0 };
            } else {
                q = 0;
            }
        } else {
            let kku = kk as u32;
            let mut qq = sig >> kku;
            let round = ((sig >> (kku - 1)) & 1) != 0;
            let low = if kku > 1 {
                (sig & ((1u64 << (kku - 1)) - 1)) != 0
            } else {
                false
            };
            if round && (low || (qq & 1) != 0) {
                qq += 1;
            }
            q = qq;
        }
        if q == 0 {
            return (0, 0, false);
        }
        let h = 63 - q.leading_zeros();
        top_exp = h as i64 - 16445;
        sig = q << (63 - h);
    }
    (sig, top_exp as i32, false)
}

fn pf_a_nib(d: u8, upper: bool) -> u8 {
    if d < 10 {
        b'0' + d
    } else if upper {
        b'A' + (d - 10)
    } else {
        b'a' + (d - 10)
    }
}

fn pf_a_exp_len(top: i32) -> usize {
    let mut v: u64 = if top < 0 { -(top as i64) as u64 } else { top as u64 };
    let mut n = 1usize;
    while v >= 10 {
        v /= 10;
        n += 1;
    }
    n + 2
}

fn pf_a_exp(out: &mut dyn Sink, top: i32, upper: bool) {
    putc(out, if upper { b'P' } else { b'p' });
    putc(out, if top < 0 { b'-' } else { b'+' });
    let mut v: u64 = if top < 0 { -(top as i64) as u64 } else { top as u64 };
    let mut tmp = [0u8; 12];
    let mut n = 0usize;
    if v == 0 {
        tmp[0] = b'0';
        n = 1;
    } else {
        while v > 0 && n < tmp.len() {
            tmp[n] = b'0' + (v % 10) as u8;
            v /= 10;
            n += 1;
        }
    }
    while n > 0 {
        n -= 1;
        putc(out, tmp[n]);
    }
}

#[allow(clippy::too_many_arguments)]
fn pf_a_body(
    out: &mut dyn Sink,
    lead: u8,
    dot: bool,
    digs: &[u8],
    pad_zeros: usize,
    top: i32,
    upper: bool,
) {
    putc(out, lead);
    if dot {
        putc(out, b'.');
    }
    putb(out, digs);
    for _ in 0..pad_zeros {
        putc(out, b'0');
    }
    pf_a_exp(out, top, upper);
}

/// `%a` / `%A`: C99 hexadecimal float (`0x1.999999999999999ap-4`). The
/// operand is parsed like `%f` (so `inf`/`nan` and hex inputs work), then
/// converted to the 64-bit long double significand with integer scaling.
/// Default precision prints the exact stored bits and trims trailing zeros;
/// an explicit precision rounds half-to-even at that hex digit and keeps
/// trailing zeros (with `#` forcing a point when precision is 0). Rounding
/// can carry the leading digit to `2` without changing the exponent, matching
/// glibc (`%.0a 1.5` -> `0x2p+0`, `%.1a 15.9` -> `0x2.0p+3`). The `0` flag
/// pads after `0x`, not before it (`%012a 1.5` -> `0x00001.8p+0`).
#[allow(clippy::too_many_arguments)]
fn pf_hexfloat(
    out: &mut dyn Sink,
    arg: Option<&[u8]>,
    plus: bool,
    space: bool,
    alt: bool,
    width: usize,
    left: bool,
    zero: bool,
    prec: Option<usize>,
    upper: bool,
    long_double: bool,
    status: &mut i32,
) {
    let (neg, mant, exp10) = match pf_float_arg(out, arg, status) {
        PfFloat::Num(n, m, e) => (n, m, e),
        PfFloat::Inf(n) => {
            pf_nonfinite(out, n, false, upper, plus, space, width, left);
            return;
        }
        PfFloat::Nan(n) => {
            pf_nonfinite(out, n, true, upper, plus, space, width, left);
            return;
        }
    };
    let (sig, top0, over) = if mant == 0 {
        (0u64, 0i32, false)
    } else {
        pf_dec_to_bin(mant, exp10)
    };
    if over {
        pf_nonfinite(out, neg, false, upper, plus, space, width, left);
        return;
    }
    let (prefix, plen) = pf_sign_prefix(neg, plus, space);
    let xch = if upper { b'X' } else { b'x' };
    let mut digs = [0u8; 16];
    let mut ndigs = 0usize;
    let mut pad_zeros = 0usize;
    let mut lead = if sig == 0 { b'0' } else { b'1' };
    let mut dot = false;
    let mut top = top0;
    if long_double && sig != 0 {
        /* x86 glibc's `%La` (used by GNU seq for every `-f` format) keeps
         * the explicit integer bit as a leading hex digit in 8..f and
         * decrements the binary exponent by 3, e.g. 1 -> 0x8p-3. */
        match prec {
            None => {
                lead = pf_a_nib((sig >> 60) as u8, upper);
                let frac = sig & ((1u64 << 60) - 1);
                for j in 0..15 {
                    digs[j] = pf_a_nib(((frac >> (56 - 4 * j)) & 15) as u8, upper);
                }
                ndigs = 15;
                while ndigs > 0 && digs[ndigs - 1] == b'0' {
                    ndigs -= 1;
                }
                dot = ndigs > 0 || alt;
                top = top0 - 3;
            }
            Some(p) => {
                dot = p > 0 || alt;
                if p < 15 {
                    let keep_bits = 4 + 4 * p;
                    let shift = (64 - keep_bits) as u32;
                    let mut q = sig >> shift;
                    let round = ((sig >> (shift - 1)) & 1) != 0;
                    let low = if shift > 1 {
                        (sig & ((1u64 << (shift - 1)) - 1)) != 0
                    } else {
                        false
                    };
                    if round && (low || (q & 1) != 0) {
                        q += 1;
                    }
                    if q == (1u64 << keep_bits) {
                        /* Rounded up to the next power of two: glibc prints
                         * the normalized 0x1p+N form rather than 0x10p+N. */
                        lead = b'1';
                        top = top0 + 1;
                        pad_zeros = p;
                    } else {
                        lead = pf_a_nib((q >> (4 * p)) as u8, upper);
                        top = top0 - 3;
                        if p > 0 {
                            for j in 0..p {
                                digs[j] = pf_a_nib(
                                    ((q >> (4 * (p - 1 - j))) & 15) as u8, upper,
                                );
                            }
                            ndigs = p;
                        }
                    }
                } else {
                    lead = pf_a_nib((sig >> 60) as u8, upper);
                    let frac = sig & ((1u64 << 60) - 1);
                    for j in 0..15 {
                        digs[j] = pf_a_nib(((frac >> (56 - 4 * j)) & 15) as u8, upper);
                    }
                    ndigs = 15;
                    if p > 15 {
                        pad_zeros = p - 15;
                    }
                    top = top0 - 3;
                }
            }
        }
    } else {
        match prec {
            None => {
                if sig != 0 {
                    let frac64 = (sig & 0x7fff_ffff_ffff_ffff) << 1;
                    for j in 0..16 {
                        digs[j] = pf_a_nib(((frac64 >> (60 - 4 * j)) & 15) as u8, upper);
                    }
                    ndigs = 16;
                    while ndigs > 0 && digs[ndigs - 1] == b'0' {
                        ndigs -= 1;
                    }
                }
                dot = ndigs > 0 || alt;
            }
            Some(p) => {
                dot = p > 0 || alt;
                if p < 16 {
                    if sig != 0 {
                        let k = 4 * p;
                        let sh = 63 - k;
                        let mut q = sig >> sh;
                        let round = ((sig >> (sh - 1)) & 1) != 0;
                        let low = if sh > 1 {
                            (sig & ((1u64 << (sh - 1)) - 1)) != 0
                        } else {
                            false
                        };
                        if round && (low || (q & 1) != 0) {
                            q += 1;
                        }
                        if q == (1u64 << (k + 1)) {
                            lead = b'2';
                            pad_zeros = p;
                        } else if p > 0 {
                            let kk = k as u32;
                            for j in 0..p {
                                digs[j] = pf_a_nib(((q >> (kk - 4 - 4 * j as u32)) & 15) as u8, upper);
                            }
                            ndigs = p;
                        }
                    } else {
                        pad_zeros = p;
                    }
                } else if p >= 16 {
                    if sig != 0 {
                        let frac64 = (sig & 0x7fff_ffff_ffff_ffff) << 1;
                        for j in 0..16 {
                            digs[j] = pf_a_nib(((frac64 >> (60 - 4 * j)) & 15) as u8, upper);
                        }
                        ndigs = 16;
                        pad_zeros = p - 16;
                    } else {
                        pad_zeros = p;
                    }
                }
            }
        }
    }
    let body_len = 1 + if dot { 1 } else { 0 } + ndigs + pad_zeros + pf_a_exp_len(top);
    let total = plen + 2 + body_len;
    let pad = if width > total { width - total } else { 0 };
    if left {
        putb(out, &prefix[..plen]);
        putc(out, b'0');
        putc(out, xch);
        pf_a_body(out, lead, dot, &digs[..ndigs], pad_zeros, top, upper);
        for _ in 0..pad {
            putc(out, b' ');
        }
    } else if zero {
        putb(out, &prefix[..plen]);
        putc(out, b'0');
        putc(out, xch);
        for _ in 0..pad {
            putc(out, b'0');
        }
        pf_a_body(out, lead, dot, &digs[..ndigs], pad_zeros, top, upper);
    } else {
        for _ in 0..pad {
            putc(out, b' ');
        }
        putb(out, &prefix[..plen]);
        putc(out, b'0');
        putc(out, xch);
        pf_a_body(out, lead, dot, &digs[..ndigs], pad_zeros, top, upper);
    }
}

/// Format one already-parsed decimal string with a single floating
/// conversion, for `seq -f/--format`.  The `seq` builtin validates the
/// directive itself; this helper only reuses printf's integer-arithmetic
/// rounding and layout so `-f` output matches `printf`/GNU seq.
#[allow(clippy::too_many_arguments)]
pub(super) fn seq_emit_float(
    out: &mut dyn Sink,
    conv: u8,
    plus: bool,
    space: bool,
    alt: bool,
    width: usize,
    left: bool,
    zero: bool,
    prec: Option<usize>,
    arg: &[u8],
) {
    let mut status = 0i32;
    match conv {
        b'f' | b'F' => pf_fixed(
            out, Some(arg), plus, space, alt, width, left, zero, prec,
            conv == b'F', &mut status,
        ),
        b'e' | b'E' => pf_scientific(
            out, Some(arg), plus, space, alt, width, left, zero, prec,
            conv == b'E', &mut status,
        ),
        b'g' | b'G' => pf_general(
            out, Some(arg), plus, space, alt, width, left, zero, prec,
            conv == b'G', &mut status,
        ),
        b'a' | b'A' => pf_hexfloat(
            out, Some(arg), plus, space, alt, width, left, zero, prec,
            conv == b'A', true, &mut status,
        ),
        _ => {}
    }
}

/// `%e` / `%E`: scientific notation with `prec` digits after the point
/// (default 6). The mantissa is rounded first so `9.999` with `%.2e`
/// promotes to `1.00e+01`, and `#` keeps the point at precision 0.
#[allow(clippy::too_many_arguments)]
fn pf_scientific(
    out: &mut dyn Sink,
    arg: Option<&[u8]>,
    plus: bool,
    space: bool,
    alt: bool,
    width: usize,
    left: bool,
    zero: bool,
    prec: Option<usize>,
    upper: bool,
    status: &mut i32,
) {
    let prec = prec.unwrap_or(6).min(18);
    let (neg, mant, exp10) = match pf_float_arg(out, arg, status) {
        PfFloat::Num(n, m, e) => (n, m, e),
        PfFloat::Inf(n) => {
            pf_nonfinite(out, n, false, upper, plus, space, width, left);
            return;
        }
        PfFloat::Nan(n) => {
            pf_nonfinite(out, n, true, upper, plus, space, width, left);
            return;
        }
    };
    let (digits, exp) = pf_sci_round(mant, exp10, prec + 1);
    let mut body = [0u8; 128];
    let mut bl = 0usize;
    body[bl] = digits[0];
    bl += 1;
    if prec > 0 || alt {
        body[bl] = b'.';
        bl += 1;
    }
    for k in 1..=prec {
        body[bl] = digits[k];
        bl += 1;
    }
    pf_push_exp(&mut body, &mut bl, exp, if upper { b'E' } else { b'e' });
    let (prefix, plen) = pf_sign_prefix(neg, plus, space);
    put_padded(out, &prefix[..plen], &body[..bl], width, left, zero);
}

/// `%g` / `%G`: choose fixed or scientific style from the exponent after
/// rounding to `prec` significant digits (default 6, 0 treated as 1), then
/// strip trailing zeros unless `#`. Scientific style is used for exponents
/// below -4 or at least `prec`, exactly as C printf does.
#[allow(clippy::too_many_arguments)]
fn pf_general(
    out: &mut dyn Sink,
    arg: Option<&[u8]>,
    plus: bool,
    space: bool,
    alt: bool,
    width: usize,
    left: bool,
    zero: bool,
    prec: Option<usize>,
    upper: bool,
    status: &mut i32,
) {
    let mut prec = prec.unwrap_or(6).min(18);
    if prec == 0 {
        prec = 1;
    }
    let (neg, mant, exp10) = match pf_float_arg(out, arg, status) {
        PfFloat::Num(n, m, e) => (n, m, e),
        PfFloat::Inf(n) => {
            pf_nonfinite(out, n, false, upper, plus, space, width, left);
            return;
        }
        PfFloat::Nan(n) => {
            pf_nonfinite(out, n, true, upper, plus, space, width, left);
            return;
        }
    };
    let (digits, exp) = pf_sci_round(mant, exp10, prec);
    let mut body = [0u8; 128];
    let mut bl = 0usize;
    let ec = if upper { b'E' } else { b'e' };
    if exp < -4 || exp >= prec as i32 {
        body[bl] = digits[0];
        bl += 1;
        if prec > 1 {
            body[bl] = b'.';
            bl += 1;
            for k in 1..prec {
                body[bl] = digits[k];
                bl += 1;
            }
            if !alt {
                while bl > 2 && body[bl - 1] == b'0' {
                    bl -= 1;
                }
                if bl > 1 && body[bl - 1] == b'.' {
                    bl -= 1;
                }
            }
        } else if alt {
            body[bl] = b'.';
            bl += 1;
        }
        pf_push_exp(&mut body, &mut bl, exp, ec);
    } else {
        let frac = (prec as i32 - 1 - exp) as usize;
        if exp < 0 {
            body[bl] = b'0';
            bl += 1;
        } else {
            for k in 0..=exp as usize {
                body[bl] = if k < prec { digits[k] } else { b'0' };
                bl += 1;
            }
        }
        let dotpos = bl;
        if frac > 0 || alt {
            body[bl] = b'.';
            bl += 1;
            for j in 0..frac {
                let k = exp + j as i32 + 1;
                body[bl] = if k >= 0 && (k as usize) < prec {
                    digits[k as usize]
                } else {
                    b'0'
                };
                bl += 1;
            }
        }
        if !alt && frac > 0 {
            while bl > dotpos + 1 && body[bl - 1] == b'0' {
                bl -= 1;
            }
            if bl == dotpos + 1 && body[dotpos] == b'.' {
                bl = dotpos;
            }
        }
    }
    let (prefix, plen) = pf_sign_prefix(neg, plus, space);
    put_padded(out, &prefix[..plen], &body[..bl], width, left, zero);
}

/// `%f`: fixed-point decimal with `prec` digits after the point (default 6),
/// done entirely in integer arithmetic - the operand is read as an exact
/// decimal `mantissa * 10^exp10`, scaled by 10^prec and rounded half-to-even,
/// so `%.0f` of 2.5 is 2 and `%.2f` of 3.14159 is 3.14 without touching
/// floating point (the kernel target builds without an FPU runtime).
#[allow(clippy::too_many_arguments)]
fn pf_fixed(
    out: &mut dyn Sink,
    arg: Option<&[u8]>,
    plus: bool,
    space: bool,
    alt: bool,
    width: usize,
    left: bool,
    zero: bool,
    prec: Option<usize>,
    upper: bool,
    status: &mut i32,
) {
    let mut prec = prec.unwrap_or(6);
    if prec > 18 {
        prec = 18;
    }
    let (neg, mant, exp10) = match pf_float_arg(out, arg, status) {
        PfFloat::Num(n, m, e) => (n, m, e),
        PfFloat::Inf(n) => {
            pf_nonfinite(out, n, false, upper, plus, space, width, left);
            return;
        }
        PfFloat::Nan(n) => {
            pf_nonfinite(out, n, true, upper, plus, space, width, left);
            return;
        }
    };
    let e = exp10 + prec as i32;
    let scaled: u128;
    if e >= 0 {
        let mut m = mant;
        let mut k = e;
        let mut sat = false;
        while k > 0 {
            m = match m.checked_mul(10) {
                Some(v) => v,
                None => {
                    sat = true;
                    break;
                }
            };
            k -= 1;
        }
        scaled = if sat { u128::MAX } else { m };
    } else {
        let mut k = -e;
        if k > 38 {
            k = 38;
        }
        let mut d: u128 = 1;
        let mut kk = k;
        while kk > 0 {
            d = d.saturating_mul(10);
            kk -= 1;
        }
        let mut q = mant / d;
        let r = mant % d;
        let twice = r.saturating_mul(2);
        if twice > d || (twice == d && (q & 1) == 1) {
            q = q.saturating_add(1);
        }
        scaled = q;
    }
    let mut scale: u128 = 1;
    for _ in 0..prec {
        scale = scale.saturating_mul(10);
    }
    let int_part = scaled / scale;
    let frac_part = scaled % scale;
    let mut body = [0u8; 80];
    let mut blen = 0usize;
    let mut tmp = [0u8; 40];
    let mut tn = 0usize;
    let mut v = int_part;
    if v == 0 {
        tmp[0] = b'0';
        tn = 1;
    } else {
        while v > 0 && tn < tmp.len() {
            tmp[tn] = b'0' + (v % 10) as u8;
            v /= 10;
            tn += 1;
        }
    }
    while tn > 0 {
        tn -= 1;
        if blen < body.len() {
            body[blen] = tmp[tn];
            blen += 1;
        }
    }
    if prec > 0 || alt {
        if blen < body.len() {
            body[blen] = b'.';
            blen += 1;
        }
        let mut fd = [b'0'; 18];
        let mut fv = frac_part;
        for k in (0..prec).rev() {
            fd[k] = b'0' + (fv % 10) as u8;
            fv /= 10;
        }
        for &b in &fd[..prec] {
            if blen < body.len() {
                body[blen] = b;
                blen += 1;
            }
        }
    }
    let mut prefix = [0u8; 1];
    let mut plen = 0usize;
    if neg {
        prefix[plen] = b'-';
        plen += 1;
    } else if plus {
        prefix[plen] = b'+';
        plen += 1;
    } else if space {
        prefix[plen] = b' ';
        plen += 1;
    }
    put_padded(out, &prefix[..plen], &body[..blen], width, left, zero);
}

/// Emit an unsigned integer in `base` with the flags of a `printf` integer
/// conversion (`%d %i %u %o %x %X`).
#[allow(clippy::too_many_arguments)]
fn pf_int(
    out: &mut dyn Sink,
    mag: u64,
    base: u64,
    upper: bool,
    minus: bool,
    plus: bool,
    space: bool,
    alt: bool,
    width: usize,
    left: bool,
    zero: bool,
    prec: Option<usize>,
) {
    let mut rev = [0u8; 24];
    let mut n = 0usize;
    let mut v = mag;
    if v == 0 {
        if prec != Some(0) {
            rev[0] = b'0';
            n = 1;
        }
    } else {
        while v > 0 {
            let d = (v % base) as u8;
            rev[n] = if d < 10 {
                b'0' + d
            } else if upper {
                b'A' + d - 10
            } else {
                b'a' + d - 10
            };
            v /= base;
            n += 1;
        }
    }
    let mut buf = [0u8; 24];
    for k in 0..n {
        buf[k] = rev[n - 1 - k];
    }
    let dlen = n;
    let mut zero = zero;
    let mut prec_pad = 0usize;
    if let Some(p) = prec {
        /* A precision on an integer conversion is the minimum digit count
         * and turns the `0` flag off (C printf rules). The zeros are streamed
         * instead of being copied into buf, so precision is not capped by the
         * 24-byte digit buffer. */
        zero = false;
        if p > dlen {
            prec_pad = p - dlen;
        }
    }
    let mut prefix = [0u8; 3];
    let mut plen = 0usize;
    if minus {
        prefix[plen] = b'-';
        plen += 1;
    } else if plus {
        prefix[plen] = b'+';
        plen += 1;
    } else if space {
        prefix[plen] = b' ';
        plen += 1;
    }
    if alt {
        if base == 16 && mag != 0 {
            prefix[plen] = b'0';
            prefix[plen + 1] = if upper { b'X' } else { b'x' };
            plen += 2;
        } else if base == 8 && prec_pad == 0 && (dlen == 0 || buf[0] != b'0') {
            prefix[plen] = b'0';
            plen += 1;
        }
    }
    let total = plen.saturating_add(prec_pad).saturating_add(dlen);
    let pad = width.saturating_sub(total);
    if left {
        out.write(&prefix[..plen]);
        put_n(out, b'0', prec_pad);
        out.write(&buf[..dlen]);
        put_n(out, b' ', pad);
    } else if zero {
        out.write(&prefix[..plen]);
        put_n(out, b'0', pad.saturating_add(prec_pad));
        out.write(&buf[..dlen]);
    } else {
        put_n(out, b' ', pad);
        out.write(&prefix[..plen]);
        put_n(out, b'0', prec_pad);
        out.write(&buf[..dlen]);
    }
}

/// Emit a string with `prec` as a maximum byte count and `width` as the
/// minimum field width (spaces on the right when `left`).
fn pf_str(out: &mut dyn Sink, s: &[u8], width: usize, left: bool, prec: Option<usize>) {
    let mut b = s;
    if let Some(p) = prec {
        if b.len() > p {
            b = &b[..p];
        }
    }
    let pad = if width > b.len() { width - b.len() } else { 0 };
    if left {
        out.write(b);
        put_n(out, b' ', pad);
    } else {
        put_n(out, b' ', pad);
        out.write(b);
    }
}

/// Length of a well-formed UTF-8 sequence starting at `b[i]` (2-4 bytes),
/// or 0 when the byte is ASCII, stray, overlong, surrogate or truncated.
fn pf_utf8_len(b: &[u8], i: usize) -> usize {
    let c = b[i];
    let (len, lo, hi) = match c {
        0xc2..=0xdf => (2usize, 0x80u8, 0xbfu8),
        0xe0 => (3, 0xa0, 0xbf),
        0xe1..=0xec => (3, 0x80, 0xbf),
        0xed => (3, 0x80, 0x9f),
        0xee..=0xef => (3, 0x80, 0xbf),
        0xf0 => (4, 0x90, 0xbf),
        0xf1..=0xf3 => (4, 0x80, 0xbf),
        0xf4 => (4, 0x80, 0x8f),
        _ => return 0,
    };
    if i + len > b.len() || b[i + 1] < lo || b[i + 1] > hi {
        return 0;
    }
    for k in i + 2..i + len {
        if b[k] & 0xc0 != 0x80 {
            return 0;
        }
    }
    len
}

/// `%q` needs the ANSI-C `$'...'` form when the operand contains a control
/// byte or bytes that are not valid UTF-8; plain printable text uses
/// backslashes (or single quotes for `%#q`).
fn pf_q_needs_ansi(b: &[u8]) -> bool {
    let mut i = 0usize;
    while i < b.len() {
        let c = b[i];
        if c < 0x20 || c == 0x7f {
            return true;
        }
        if c < 0x80 {
            i += 1;
            continue;
        }
        let l = pf_utf8_len(b, i);
        if l == 0 {
            return true;
        }
        i += l;
    }
    false
}

fn pf_q_octal(out: &mut dyn Sink, c: u8) {
    putc(out, b'\\');
    putc(out, b'0' + (c >> 6));
    putc(out, b'0' + ((c >> 3) & 7));
    putc(out, b'0' + (c & 7));
}

/// Bash's `%q` ANSI-C quoting form: `$'...'` with the same short escapes
/// (`\a \b \t \n \v \f \r \E`), `\'`/`\\`, three-digit octal for other
/// control and malformed bytes, and valid UTF-8 left readable.
fn pf_q_ansi(out: &mut dyn Sink, b: &[u8]) {
    putb(out, b"$'");
    let mut i = 0usize;
    while i < b.len() {
        let c = b[i];
        if c >= 0x80 {
            let l = pf_utf8_len(b, i);
            if l > 0 {
                putb(out, &b[i..i + l]);
                i += l;
            } else {
                pf_q_octal(out, c);
                i += 1;
            }
            continue;
        }
        match c {
            0x07 => putb(out, b"\\a"),
            0x08 => putb(out, b"\\b"),
            b'\t' => putb(out, b"\\t"),
            b'\n' => putb(out, b"\\n"),
            0x0b => putb(out, b"\\v"),
            0x0c => putb(out, b"\\f"),
            b'\r' => putb(out, b"\\r"),
            0x1b => putb(out, b"\\E"),
            b'\'' => putb(out, b"\\'"),
            b'\\' => putb(out, b"\\\\"),
            0x20..=0x7e => putc(out, c),
            _ => pf_q_octal(out, c),
        }
        i += 1;
    }
    putc(out, b'\'');
}

/// Bash's default `%q` quoting for control-free text: backslash-escape the
/// shell metacharacters, `#` only at the start of the word and `~` only
/// where bash's tilde expansion can see it (word start, or right after
/// `=`/`:`). Safe punctuation stays bare, and valid UTF-8 is emitted raw.
fn pf_q_plain(out: &mut dyn Sink, b: &[u8]) {
    if b.is_empty() {
        putb(out, b"''");
        return;
    }
    let mut i = 0usize;
    while i < b.len() {
        let c = b[i];
        if c >= 0x80 {
            let l = pf_utf8_len(b, i);
            if l > 0 {
                putb(out, &b[i..i + l]);
                i += l;
            } else {
                pf_q_octal(out, c);
                i += 1;
            }
            continue;
        }
        let prev = if i == 0 { 0 } else { b[i - 1] };
        let safe = c.is_ascii_alphanumeric()
            || matches!(c, b'@' | b'%' | b'+' | b'=' | b':' | b'/' | b'-' | b'_' | b'.')
            || (c == b'#' && i > 0)
            || (c == b'~' && i > 0 && prev != b'=' && prev != b':');
        if safe {
            putc(out, c);
        } else {
            putc(out, b'\\');
            putc(out, c);
        }
        i += 1;
    }
}

/// Bash's `%#q`: prefer single quotes (`'a b'`, embedding `'` as `'\''`)
/// when the operand has no control/malformed bytes; anything that would be
/// awkward inside single quotes still falls back to the `$'...'` form.
fn pf_q_alt(out: &mut dyn Sink, b: &[u8]) {
    if b.is_empty() {
        putb(out, b"''");
        return;
    }
    if pf_q_needs_ansi(b) {
        pf_q_ansi(out, b);
        return;
    }
    putc(out, b'\'');
    for &c in b {
        if c == b'\'' {
            putb(out, b"'\\''");
        } else {
            putc(out, c);
        }
    }
    putc(out, b'\'');
}

/// Format `%q`/`%#q`: quote the operand first, then apply precision and
/// width to the quoted text (bash's `%.3q` on `a b` yields `a\ `, not a
/// truncated operand re-quoted).
fn pf_quote(
    out: &mut dyn Sink,
    arg: &[u8],
    width: usize,
    left: bool,
    prec: Option<usize>,
    alt: bool,
) {
    let mut cap = Capture::new();
    if alt {
        pf_q_alt(&mut cap, arg);
    } else if pf_q_needs_ansi(arg) {
        pf_q_ansi(&mut cap, arg);
    } else {
        pf_q_plain(&mut cap, arg);
    }
    pf_str(out, &cap.buf[..cap.len], width, left, prec);
}

fn next_arg<'a>(args: &[&'a [u8]], ai: &mut usize) -> Option<&'a [u8]> {
    if *ai < args.len() {
        let a = args[*ai];
        *ai += 1;
        Some(a)
    } else {
        None
    }
}

/// `printf format [arg...]`: POSIX formatted output. nsh had no `printf`, so
/// every script that used `printf '%s\n' "$x"` or `printf '%05d'` failed with
/// "printf: command not found" (status 127).
///
/// Supported: backslash escapes in the format (`\n \t \r \a \b \e \f \v \\ \"
/// \' \nnn` octal, `\xHH`, `\uHHHH`, `\UHHHHHHHH`); `%%` and the conversions
/// `%s %b %c %q %d %i %u %o %x %X %f %F %e %E %g %G %(fmt)T`; flags `- + space # 0`;
/// field width and precision (literal or `*`); length modifiers are accepted
/// and ignored (every integer is 64-bit). The format is reused until the
/// arguments run out; `%b` interprets escapes in its argument and `\c` stops
/// all output; `%q` shell-quotes its operand (backslash escapes, `$'...'` for
/// control/non-UTF-8 bytes) and `%#q` prefers single quotes. A missing
/// argument is empty / zero; an unknown conversion is reported as an invalid
/// format character.
fn cmd_printf(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut var: Option<&[u8]> = None;
    let mut fi = 1usize;
    while fi < cmd.argc {
        let a = cmd.argv[fi];
        if a == b"--" {
            fi += 1;
            break;
        }
        if a.len() > 1 && a[0] == b'-' {
            if a[1] == b'v' {
                let name: &[u8];
                if a.len() > 2 {
                    name = &a[2..];
                    fi += 1;
                } else if fi + 1 < cmd.argc {
                    name = cmd.argv[fi + 1];
                    fi += 2;
                } else {
                    eputs(out, "printf: -v: option requires an argument\n");
                    eputs(out, "printf: usage: printf [-v var] format [arguments]\n");
                    return 2;
                }
                if !read_is_ident(name) {
                    eputs(out, "printf: ");
                    eputb(out, name);
                    eputs(out, ": not a valid identifier\n");
                    return 2;
                }
                if name.len() > 16 {
                    eputs(out, "printf: ");
                    eputb(out, name);
                    eputs(out, ": name too long (max 16 bytes)\n");
                    return 2;
                }
                if shell.is_var_readonly(name) {
                    eputs(out, "printf: ");
                    eputb(out, name);
                    eputs(out, ": readonly variable\n");
                    return 1;
                }
                var = Some(name);
                continue;
            }
            eputs(out, "printf: -");
            eputc(out, a[1]);
            eputs(out, ": invalid option\n");
            eputs(out, "printf: usage: printf [-v var] format [arguments]\n");
            return 2;
        }
        break;
    }
    if fi >= cmd.argc {
        eputs(out, "printf: usage: printf [-v var] format [arguments]\n");
        return 2;
    }
    let fmt = cmd.argv[fi];
    let args = &cmd.argv[fi + 1..cmd.argc];
    match var {
        Some(name) => {
            let mut vs = VarSink {
                data: Capture::new(),
                err: &mut *out,
            };
            let status = printf_format(fmt, args, &mut vs);
            shell.set_var(name, &vs.data.buf[..vs.data.len]);
            status
        }
        None => printf_format(fmt, args, out),
    }
}

/// Sink for `printf -v`: formatted text is captured, diagnostics pass through.
struct VarSink<'a> {
    data: Capture,
    err: &'a mut dyn Sink,
}

impl<'a> Sink for VarSink<'a> {
    fn write(&mut self, data: &[u8]) {
        self.data.write(data);
    }
    fn write_err(&mut self, data: &[u8]) {
        self.err.write(data);
    }
}

pub(super) fn printf_format(fmt: &[u8], args: &[&[u8]], out: &mut dyn Sink) -> i32 {
    let mut ai = 0usize;
    let mut status = 0i32;
    loop {
        let start_ai = ai;
        let mut stop = false;
        let mut k = 0usize;
        while k < fmt.len() {
            let c = fmt[k];
            if c == b'\\' {
                k += 1;
                if k < fmt.len() {
                    fmt_escape(out, fmt, &mut k);
                } else {
                    putc(out, b'\\');
                }
                continue;
            }
            if c != b'%' {
                putc(out, c);
                k += 1;
                continue;
            }
            k += 1;
            if k >= fmt.len() {
                eputs(out, "printf: '%': missing format character\n");
                return 1;
            }
            if fmt[k] == b'%' {
                putc(out, b'%');
                k += 1;
                continue;
            }
            /* `%(strftime)T`: format the epoch argument (or the current time
             * when omitted / negative) with the shell date formatter. */
            if fmt[k] == b'(' {
                let fstart = k + 1;
                let mut fend = fstart;
                while fend < fmt.len() && fmt[fend] != b')' { fend += 1; }
                if fend < fmt.len() && fend + 1 < fmt.len() && fmt[fend + 1] == b'T' {
                    let tfmt = &fmt[fstart..fend];
                    let arg = next_arg(args, &mut ai);
                    let sec = match arg {
                        None => -1,
                        Some(a) => pf_signed(&pf_num(Some(a), out, &mut status)),
                    };
                    let offset_opt = crate::sys::tz_hours();
                    let off = offset_opt.unwrap_or(0) * 3600;
                    let epoch = if sec < 0 {
                        match crate::sys::localtime() {
                            Some(t) => date_days_from_civil(t.year as i64, t.month as u32, t.day as u32) * 86400
                                + (t.hour as i64 * 3600 + t.minute as i64 * 60 + t.second as i64) - off,
                            None => 0,
                        }
                    } else {
                        sec
                    };
                    let dt = date_from_epoch(epoch, off);
                    let zone: &[u8] = if offset_opt.is_some() { b"" } else { b"zone unavailable" };
                    date_format(out, tfmt, &dt, off, zone);
                    k = fend + 2;
                    continue;
                }
            }
            let mut left = false;
            let mut plus = false;
            let mut space = false;
            let mut alt = false;
            let mut zero = false;
            while k < fmt.len() {
                match fmt[k] {
                    b'-' => left = true,
                    b'+' => plus = true,
                    b' ' => space = true,
                    b'#' => alt = true,
                    b'0' => zero = true,
                    _ => break,
                }
                k += 1;
            }
            let mut width = 0usize;
            if k < fmt.len() && fmt[k] == b'*' {
                k += 1;
                let w = pf_signed(&pf_num(next_arg(args, &mut ai), out, &mut status));
                if w < 0 {
                    left = true;
                    width = (w.unsigned_abs() as usize).min(PF_FIELD_LIMIT);
                } else {
                    width = (w as usize).min(PF_FIELD_LIMIT);
                }
            } else {
                while k < fmt.len() && fmt[k].is_ascii_digit() {
                    width = width
                        .saturating_mul(10)
                        .saturating_add((fmt[k] - b'0') as usize)
                        .min(PF_FIELD_LIMIT);
                    k += 1;
                }
            }
            let mut prec: Option<usize> = None;
            if k < fmt.len() && fmt[k] == b'.' {
                k += 1;
                if k < fmt.len() && fmt[k] == b'*' {
                    k += 1;
                    let pv = pf_signed(&pf_num(next_arg(args, &mut ai), out, &mut status));
                    if pv >= 0 {
                        prec = Some((pv as usize).min(PF_FIELD_LIMIT));
                    }
                } else {
                    let mut p = 0usize;
                    while k < fmt.len() && fmt[k].is_ascii_digit() {
                        p = p
                            .saturating_mul(10)
                            .saturating_add((fmt[k] - b'0') as usize)
                            .min(PF_FIELD_LIMIT);
                        k += 1;
                    }
                    prec = Some(p);
                }
            }
            while k < fmt.len() && matches!(fmt[k], b'h' | b'l' | b'L' | b'j' | b'z' | b't') {
                k += 1;
            }
            if k >= fmt.len() {
                eputs(out, "printf: %: invalid format character\n");
                return 1;
            }
            let conv = fmt[k];
            k += 1;
            match conv {
                b's' => {
                    let a = next_arg(args, &mut ai).unwrap_or(b"");
                    pf_str(out, a, width, left, prec);
                }
                b'c' => {
                    let a = next_arg(args, &mut ai).unwrap_or(b"");
                    /* Bash's printf emits one NUL byte when the operand (or the
                     * whole argument list) is empty, not zero bytes. */
                    if a.is_empty() {
                        pf_str(out, &[0u8], width, left, None);
                    } else {
                        pf_str(out, &a[..1], width, left, None);
                    }
                }
                b'b' => {
                    let a = next_arg(args, &mut ai).unwrap_or(b"");
                    let mut cap = Capture::new();
                    let mut i = 0usize;
                    while i < a.len() {
                        if a[i] == b'\\' && i + 1 < a.len() {
                            i += 1;
                            if b_escape(&mut cap, a, &mut i) {
                                stop = true;
                                break;
                            }
                        } else {
                            cap.write(&a[i..i + 1]);
                            i += 1;
                        }
                    }
                    pf_str(out, &cap.buf[..cap.len], width, left, prec);
                }
                b'q' => {
                    let a = next_arg(args, &mut ai).unwrap_or(b"");
                    pf_quote(out, a, width, left, prec, alt);
                }
                b'd' | b'i' => {
                    let n = pf_num(next_arg(args, &mut ai), out, &mut status);
                    let v = pf_signed(&n);
                    let minus = v < 0;
                    let mag = if v < 0 { v.wrapping_neg() as u64 } else { v as u64 };
                    pf_int(out, mag, 10, false, minus, plus, space, alt, width, left, zero, prec);
                }
                b'u' => {
                    let n = pf_num(next_arg(args, &mut ai), out, &mut status);
                    pf_int(out, pf_unsigned(&n), 10, false, false, false, false, alt, width, left, zero, prec);
                }
                b'o' => {
                    let n = pf_num(next_arg(args, &mut ai), out, &mut status);
                    pf_int(out, pf_unsigned(&n), 8, false, false, false, false, alt, width, left, zero, prec);
                }
                b'x' | b'X' => {
                    let n = pf_num(next_arg(args, &mut ai), out, &mut status);
                    pf_int(out, pf_unsigned(&n), 16, conv == b'X', false, false, false, alt, width, left, zero, prec);
                }
                b'f' | b'F' => {
                    let a = next_arg(args, &mut ai);
                    pf_fixed(out, a, plus, space, alt, width, left, zero, prec, conv == b'F', &mut status);
                }
                b'e' | b'E' => {
                    let a = next_arg(args, &mut ai);
                    pf_scientific(out, a, plus, space, alt, width, left, zero, prec, conv == b'E', &mut status);
                }
                b'g' | b'G' => {
                    let a = next_arg(args, &mut ai);
                    pf_general(out, a, plus, space, alt, width, left, zero, prec, conv == b'G', &mut status);
                }
                b'a' | b'A' => {
                    let a = next_arg(args, &mut ai);
                    pf_hexfloat(out, a, plus, space, alt, width, left, zero, prec, conv == b'A', false, &mut status);
                }
                _ => {
                    eputs(out, "printf: %");
                    eputc(out, conv);
                    eputs(out, ": invalid format character\n");
                    return 1;
                }
            }
            if stop {
                break;
            }
        }
        if stop || ai >= args.len() || ai == start_ai {
            break;
        }
    }
    status
}

fn mkdir_one(_shell: &Shell, ap: &str) -> bool {
    fs::mkdir(ap)
}

const MKDIR_HELP: &str = r#"Usage: mkdir [OPTION]... DIRECTORY...
Create the DIRECTORY(ies), if they do not already exist.

Mandatory arguments to long options are mandatory for short options too.
  -m, --mode=MODE   set file mode (as in chmod), not a=rwx - umask
  -p, --parents     no error if existing, make parent directories as needed
  -v, --verbose     print a message for each created directory
  -Z                   set SELinux security context of each created directory
                         to the default type
      --context[=CTX]  like -Z, or if CTX is specified then set the SELinux
                         or SMACK security context to CTX
      --help     display this help and exit
      --version  output version information and exit

GNU coreutils online help: <https://www.gnu.org/software/coreutils/>
Report any translation bugs to <https://translationproject.org/team/>
Full documentation <https://www.gnu.org/software/coreutils/mkdir>
or available locally via: info '(coreutils) mkdir invocation'
"#;

fn mkdir_diag(out: &mut dyn Sink, path: &[u8], why: &str) {
    puts(out, "mkdir: cannot create directory '");
    putb(out, path);
    puts(out, "': ");
    puts(out, why);
    putc(out, b'\n');
}

/// GNU mkdir accepts octal modes (up to four octal digits) and comma-separated
/// symbolic clauses such as `u=rwx,g=` or `+x`; anything else is rejected
/// before any directory is created.
fn mkdir_mode_clause_ok(part: &[u8]) -> bool {
    if part.is_empty() {
        return false;
    }
    let mut i = 0usize;
    while i < part.len() && matches!(part[i], b'u' | b'g' | b'o' | b'a') {
        i += 1;
    }
    if i >= part.len() || !matches!(part[i], b'+' | b'-' | b'=') {
        return false;
    }
    i += 1;
    if i == part.len() {
        return true;
    }
    if i + 1 == part.len() && matches!(part[i], b'u' | b'g' | b'o') {
        return true;
    }
    while i < part.len() {
        if !matches!(part[i], b'r' | b'w' | b'x' | b'X' | b's' | b't') {
            return false;
        }
        i += 1;
    }
    true
}

fn mkdir_mode_valid(mode: &[u8]) -> bool {
    if mode.is_empty() {
        return false;
    }
    if mode.len() <= 4 && mode.iter().all(|&c| (b'0'..=b'7').contains(&c)) {
        return true;
    }
    let mut start = 0usize;
    for i in 0..=mode.len() {
        if i == mode.len() || mode[i] == b',' {
            if !mkdir_mode_clause_ok(&mode[start..i]) {
                return false;
            }
            start = i + 1;
        }
    }
    true
}

fn cmd_mkdir(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    /* GNU coreutils 8.32 getopt_long scanning. `-p`/`-v` and their long
     * spellings create directories; `-m`/`-Z`/`--context` are accepted as
     * compatibility switches (NovusFS has a flat permission model with no
     * mode or SELinux metadata to store). Unknown options abort before any
     * directory is created, and all diagnostics carry GNU's Try footer. */
    let mut parents = false;
    let mut verbose = false;
    let mut mode_arg: Option<&[u8]> = None;
    let mut paths: [&[u8]; MAX_ARGS] = [&[]; MAX_ARGS];
    let mut pc = 0usize;
    let mut opts_done = false;
    let opts_tbl: [&[u8]; 6] = [
        b"context", b"mode", b"parents", b"verbose", b"help", b"version",
    ];
    let mut k = 1usize;
    while k < cmd.argc {
        let a = cmd.argv[k];
        if !opts_done && a == b"--" {
            opts_done = true;
            k += 1;
            continue;
        }
        if !opts_done && a.len() > 2 && a[0] == b'-' && a[1] == b'-' {
            let body = &a[2..];
            let eq_at = body.iter().position(|&c| c == b'=');
            let key: &[u8] = match eq_at { Some(q) => &body[..q], None => body };
            let (idx, count) = long_resolve_table(key, &opts_tbl);
            if count == 0 {
                puts(out, "mkdir: unrecognized option '");
                putb(out, a);
                puts(out, "'\nTry 'mkdir --help' for more information.\n");
                return 1;
            }
            if count > 1 {
                long_ambig_msg("mkdir", a, key, &opts_tbl, out);
                return 1;
            }
            let name = opts_tbl[idx];
            let need_arg = name == b"mode";
            let opt_arg = name == b"context";
            if eq_at.is_some() && !need_arg && !opt_arg {
                puts(out, "mkdir: option '--");
                putb(out, name);
                puts(out, "' doesn't allow an argument\nTry 'mkdir --help' for more information.\n");
                return 1;
            }
            if need_arg {
                let val: &[u8] = if let Some(q) = eq_at {
                    &body[q + 1..]
                } else if k + 1 < cmd.argc {
                    k += 1;
                    cmd.argv[k]
                } else {
                    puts(out, "mkdir: option '--mode' requires an argument\nTry 'mkdir --help' for more information.\n");
                    return 1;
                };
                mode_arg = Some(val);
            }
            if name == b"help" {
                out.write(MKDIR_HELP.as_bytes());
                return 0;
            }
            if name == b"version" {
                puts(out, "mkdir (Novus OS nsh) 1.0\n");
                return 0;
            }
            if name == b"parents" {
                parents = true;
            } else if name == b"verbose" {
                verbose = true;
            }
            k += 1;
            continue;
        }
        if !opts_done && a.len() > 1 && a[0] == b'-' && a != b"-" {
            let mut j = 1usize;
            while j < a.len() {
                let ch = a[j];
                match ch {
                    b'p' => {
                        parents = true;
                        j += 1;
                    }
                    b'v' => {
                        verbose = true;
                        j += 1;
                    }
                    b'Z' => {
                        j += 1;
                    }
                    b'm' => {
                        let val: &[u8];
                        if j + 1 < a.len() {
                            val = &a[j + 1..];
                        } else if k + 1 < cmd.argc {
                            k += 1;
                            val = cmd.argv[k];
                        } else {
                            puts(out, "mkdir: option requires an argument -- 'm'\nTry 'mkdir --help' for more information.\n");
                            return 1;
                        }
                        mode_arg = Some(val);
                        j = a.len();
                    }
                    _ => {
                        puts(out, "mkdir: invalid option -- '");
                        putc(out, ch);
                        puts(out, "'\nTry 'mkdir --help' for more information.\n");
                        return 1;
                    }
                }
            }
            k += 1;
            continue;
        }
        if pc < MAX_ARGS {
            paths[pc] = a;
            pc += 1;
        }
        k += 1;
    }
    /* No operand used to run the loop zero times and return 0, so `mkdir`
     * with an expanded-to-nothing variable reported success and the installer
     * that trusted it wrote into a directory that was never created. */
    if pc == 0 {
        puts(out, "mkdir: missing operand\nTry 'mkdir --help' for more information.\n");
        return 1;
    }
    if let Some(mode) = mode_arg {
        if !mkdir_mode_valid(mode) {
            puts(out, "mkdir: invalid mode '");
            putb(out, mode);
            puts(out, "'\n");
            return 1;
        }
    }
    let mut status = 0;
    for pi in 0..pc {
        if paths[pi].is_empty() {
            mkdir_diag(out, b"", "No such file or directory");
            status = 1;
            continue;
        }
        let mut abs = [0u8; PATH_MAX];
        let n = shell.abs_path(paths[pi], &mut abs);
        if n == 0 {
            puts(out, "mkdir: path too long\n");
            status = 1;
            continue;
        }
        let ap = to_str(&abs[..n]);
        if parents {
            // Walk components, creating each that is missing.
            let mut acc = [0u8; PATH_MAX];
            let mut acc_len = 0usize;
            let mut failed = false;
            if abs[0] == b'/' {
                acc[0] = b'/';
                acc_len = 1;
            }
            let mut i = if abs[0] == b'/' { 1 } else { 0 };
            while i <= n {
                let mut j = i;
                while j < n && abs[j] != b'/' {
                    j += 1;
                }
                if j > i {
                    if acc_len > 0 && acc_len < PATH_MAX && acc[acc_len - 1] != b'/' {
                        acc[acc_len] = b'/';
                        acc_len += 1;
                    }
                    let mut k = i;
                    while k < j && acc_len < PATH_MAX {
                        acc[acc_len] = abs[k];
                        acc_len += 1;
                        k += 1;
                    }
                    let cur = to_str(&acc[..acc_len]);
                    /* Report the component with the spelling the user typed:
                     * relative operands should print `f`, not `/cwd/f`. */
                    let prefix_len = if paths[pi].first() == Some(&b'/') {
                        0usize
                    } else if shell.cwd_len == 1 && shell.cwd[0] == b'/' {
                        1usize
                    } else if n > shell.cwd_len && abs.starts_with(&shell.cwd[..shell.cwd_len]) {
                        shell.cwd_len + 1
                    } else {
                        n
                    };
                    let disp_comp: &[u8] = if paths[pi].first() == Some(&b'/') || prefix_len >= n || j < prefix_len {
                        cur.as_bytes()
                    } else {
                        &abs[prefix_len..j]
                    };
                    match fs::stat(cur) {
                        Some(st) if st.mode != fs::MODE_DIR => {
                            /* A regular file in the middle is "Not a
                             * directory"; the target itself is "File exists",
                             * matching GNU mkdir -p. */
                            let why = if j >= n { "File exists" } else { "Not a directory" };
                            mkdir_diag(out, disp_comp, why);
                            status = 1;
                            failed = true;
                            break;
                        }
                        Some(_) => {}
                        None => {
                            if !mkdir_one(shell, cur) {
                                mkdir_diag(out, disp_comp, "No such file or directory");
                                status = 1;
                                failed = true;
                                break;
                            }
                            if verbose {
                                puts(out, "mkdir: created directory '");
                                putb(out, cur.as_bytes());
                                puts(out, "'\n");
                            }
                        }
                    }
                }
                i = j + 1;
            }
            /* Every component either existed or was just created, yet the
             * target may still not be a directory: `mkdir -p f` and
             * `mkdir -p f/x` both walk over a regular file at `f` and "succeed"
             * doing nothing (the second one then fails on its own). GNU reports
             * "File exists" and exits 1, and so must this: an installer that
             * mistook that for a created directory writes into a file path. */
            if !failed {
                let made = fs::stat(ap).map(|s| s.mode == fs::MODE_DIR).unwrap_or(false);
                if !made {
                    mkdir_diag(out, paths[pi], "File exists");
                    status = 1;
                }
            }
        } else {
            if fs::stat(ap).is_some() {
                mkdir_diag(out, paths[pi], "File exists");
                status = 1;
            } else if !mkdir_one(shell, ap) {
                mkdir_diag(out, paths[pi], "No such file or directory");
                status = 1;
            } else if verbose {
                puts(out, "mkdir: created directory '");
                putb(out, paths[pi]);
                puts(out, "'\n");
            }
        }
    }
    status
}

/* One entry of a directory, fetched without keeping the listing open.
 *
 * The kernel gives a task sixteen descriptors in total (TASK_FD_MAX in
 * kernel/sched.h; 0..2 are stdio), and `readdir` starts again at entry zero
 * on a fresh descriptor. A recursive walk that holds its parent open across
 * the subtree therefore runs out of descriptors around depth thirteen and
 * everything below that point silently disappears: `tree` still exited 0,
 * `cp -r` reported success while skipping deep directories, and `rm -r` left
 * them behind. Asking for "entry number N" one at a time keeps exactly one
 * descriptor alive, and costs no more than before, because every `readdir`
 * already rescans the directory from the top to honour its skip index. */
pub(super) enum DirPick {
    Entry(fs::DirEntry),
    End,
    Unopenable,
    Unreadable,
}

pub(super) fn dir_entry_at(ap: &str, index: usize) -> DirPick {
    let Some(fd) = fs::opendir(ap) else {
        return DirPick::Unopenable;
    };
    let mut seen = 0usize;
    let mut pick = DirPick::End;
    loop {
        match fs::readdir(fd) {
            Some(Some(e)) => {
                if seen == index {
                    pick = DirPick::Entry(e);
                    break;
                }
                seen += 1;
            }
            Some(None) => break,
            None => {
                pick = DirPick::Unreadable;
                break;
            }
        }
    }
    fs::close(fd);
    pick
}

fn dir_error(out: &mut dyn Sink, cmd: &str, path: &[u8], what: &str) {
    puts(out, cmd);
    puts(out, ": ");
    putb(out, path);
    puts(out, ": ");
    puts(out, what);
    putc(out, b'\n');
}

/* Back ends hand out the synthetic `.` and `..` entries, and a recursive walk
 * that descends into them never reaches the bottom: `.` re-opens the
 * directory it came from (bounded only by the depth guard), `..` walks back
 * up and re-enters the subtree. `find` has always filtered them; the walkers
 * below did not, and the old descriptor-starved code hid the damage by
 * running out of descriptors a few levels in. */
fn is_dot_entry(name: &str) -> bool {
    name == "." || name == ".."
}

/* `prog` names the command in every message: `rm` deletes, and `mv` runs the
 * same walk to drop a source it has already copied to another mount. */
fn remove_recursive(
    prog: &str,
    shell: &Shell,
    ap: &str,
    path: &[u8],
    out: &mut dyn Sink,
    status: &mut i32,
    verbose: bool,
) {
    match fs::stat(ap) {
        None => {
            puts(out, prog);
            puts(out, ": cannot remove: ");
            putb(out, path);
            puts(out, ": no such file or directory\n");
            *status = 1;
        }
        Some(st) if st.mode == fs::MODE_DIR => {
            /* Step over the synthetic `.`/`..` at the head of the listing,
             * then take the first real entry until the directory is empty:
             * removing a child shifts the rest down, so an advancing index
             * would skip every other one. */
            let mut base = 0usize;
            while let DirPick::Entry(e) = dir_entry_at(ap, base) {
                if !is_dot_entry(e.name()) {
                    break;
                }
                base += 1;
            }
            loop {
                let e = match dir_entry_at(ap, base) {
                    DirPick::Entry(e) => e,
                    DirPick::End => break,
                    DirPick::Unopenable => {
                        dir_error(out, prog, path, "cannot open directory");
                        *status = 1;
                        return;
                    }
                    DirPick::Unreadable => {
                        dir_error(out, prog, path, "cannot read directory");
                        *status = 1;
                        return;
                    }
                };
                let nm = e.name();
                let mut child = [0u8; PATH_MAX];
                let cl = join_path(path, nm.as_bytes(), &mut child);
                let mut cab = [0u8; PATH_MAX];
                let cn = shell.abs_path(&child[..cl], &mut cab);
                let cap = to_str(&cab[..cn]);
                remove_recursive(prog, shell, cap, &child[..cl], out, status, verbose);
                /* Nothing came off: another pass would spin on the same
                 * entry forever. */
                if let DirPick::Entry(next) = dir_entry_at(ap, base) {
                    if next.name() == nm {
                        dir_error(out, prog, &child[..cl], "cannot remove");
                        *status = 1;
                        return;
                    }
                }
            }
            if fs::unlink(ap) {
                if verbose {
                    puts(out, "removed directory '");
                    putb(out, path);
                    puts(out, "'\n");
                }
            } else if *status == 0 {
                puts(out, prog);
                puts(out, ": cannot remove directory: ");
                putb(out, path);
                putc(out, b'\n');
                *status = 1;
            }
        }
        Some(_) => {
            if fs::unlink(ap) {
                if verbose {
                    puts(out, "removed '");
                    putb(out, path);
                    puts(out, "'\n");
                }
            } else {
                puts(out, prog);
                puts(out, ": cannot remove: ");
                putb(out, path);
                putc(out, b'\n');
                *status = 1;
            }
        }
    }
}

const RM_HELP: &str = r##"Usage: rm [OPTION]... [FILE]...
Remove (unlink) the FILE(s).

  -f, --force           ignore nonexistent files and arguments, never prompt
  -i                    prompt before every removal
  -I                    prompt once before removing more than three files, or
                          when removing recursively; less intrusive than -i,
                          while still giving protection against most mistakes
      --interactive[=WHEN]  prompt according to WHEN: never, once (-I), or
                          always (-i); without WHEN, prompt always
      --one-file-system  when removing a hierarchy recursively, skip any
                          directory that is on a file system different from
                          that of the corresponding command line argument
      --no-preserve-root  do not treat '/' specially
      --preserve-root[=all]  do not remove '/' (default);
                              with 'all', reject any command line argument
                              on a separate device from its parent
  -r, -R, --recursive   remove directories and their contents recursively
  -d, --dir             remove empty directories
  -v, --verbose         explain what is being done
      --help     display this help and exit
      --version  output version information and exit

By default, rm does not remove directories.  Use the --recursive (-r or -R)
option to remove each listed directory, too, along with all of its contents.

To remove a file whose name starts with a '-', for example '-foo',
use one of these commands:
  rm -- -foo

  rm ./-foo

Note that if you use rm to remove a file, it might be possible to recover
some of its contents, given sufficient expertise and/or time.  For greater
assurance that the contents are truly unrecoverable, consider using shred.

GNU coreutils online help: <https://www.gnu.org/software/coreutils/>
Report any translation bugs to <https://translationproject.org/team/>
Full documentation <https://www.gnu.org/software/coreutils/rm>
or available locally via: info '(coreutils) rm invocation'
"##;

fn cmd_rm(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    /* GNU coreutils 8.32 rm option table.  The implemented set is the
     * non-interactive one used by scripts: -f, -r/-R, -d, -v plus the common
     * compatibility switches --one-file-system/--preserve-root.  Options that
     * require asking the user (-i/-I/--interactive) or overriding the root
     * failsafe refuse explicitly instead of deleting silently. */
    const LONG: &[(&[u8], u8)] = &[
        (b"force", 0), (b"interactive", 1), (b"one-file-system", 2),
        (b"no-preserve-root", 3), (b"preserve-root", 4),
        (b"-presume-input-tty", 5), (b"recursive", 6), (b"dir", 7),
        (b"verbose", 8), (b"help", 9), (b"version", 10),
    ];
    let mut recursive = false;
    let mut force = false;
    let mut dir_ok = false;
    let mut verbose = false;
    let mut paths: [&[u8]; MAX_ARGS] = [&[]; MAX_ARGS];
    let mut pc = 0usize;
    let mut opts_done = false;
    let mut k = 1usize;
    while k < cmd.argc {
        let a = cmd.argv[k];
        if !opts_done && a == b"--" {
            opts_done = true;
            k += 1;
            continue;
        }
        if !opts_done && a.len() > 2 && a[0] == b'-' && a[1] == b'-' {
            let (id, val, name) = match long_opt_table("rm", a, LONG, out) {
                Ok(v) => v,
                Err(()) => return 1,
            };
            if val.is_some() && (id == 9 || id == 10) {
                return long_no_arg("rm", name, out);
            }
            match id {
                0 => force = true,
                1 => return unsupported_opt("rm", true, name, out),
                2 => {} /* single NovusFS namespace: no mount crossings */
                3 => return unsupported_opt("rm", true, name, out),
                4 | 5 => {} /* preserve-root default and Gnulib internal switch */
                6 => recursive = true,
                7 => dir_ok = true,
                8 => verbose = true,
                9 => { out.write(RM_HELP.as_bytes()); return 0; }
                10 => { puts(out, "rm (Novus OS nsh) 1.0\n"); return 0; }
                _ => return 1,
            }
            k += 1;
            continue;
        }
        if !opts_done && a.len() > 1 && a[0] == b'-' && a != b"-" {
            let mut j = 1usize;
            while j < a.len() {
                match a[j] {
                    b'r' | b'R' => recursive = true,
                    b'f' => force = true,
                    b'd' => dir_ok = true,
                    b'v' => verbose = true,
                    b'i' | b'I' => return unsupported_opt("rm", false, &a[j..j + 1], out),
                    ch => {
                        puts(out, "rm: invalid option -- '");
                        putc(out, ch);
                        puts(out, "'\nTry 'rm --help' for more information.\n");
                        return 1;
                    }
                }
                j += 1;
            }
            k += 1;
            continue;
        }
        if pc < MAX_ARGS {
            paths[pc] = a;
            pc += 1;
        }
        k += 1;
    }
    if pc == 0 {
        if force {
            return 0;
        }
        puts(out, "rm: missing operand\nTry 'rm --help' for more information.\n");
        return 1;
    }
    let mut status = 0;
    for pi in 0..pc {
        let disp = paths[pi];
        if disp.is_empty() {
            if !force {
                puts(out, "rm: cannot remove '': No such file or directory\n");
                status = 1;
            }
            continue;
        }
        let mut abs = [0u8; PATH_MAX];
        let n = shell.abs_path(disp, &mut abs);
        if n == 0 {
            if !force {
                puts(out, "rm: path too long\n");
                status = 1;
            }
            continue;
        }
        let ap = to_str(&abs[..n]);
        if recursive && ap == "/" {
            puts(out, "rm: it is dangerous to operate recursively on '/'\nrm: use --no-preserve-root to override this failsafe\n");
            status = 1;
            continue;
        }
        if recursive && (disp == b"." || disp == b"..") {
            puts(out, "rm: refusing to remove '.' or '..' directory: skipping '");
            putb(out, disp);
            puts(out, "'\n");
            status = 1;
            continue;
        }
        match fs::stat(ap) {
            None => {
                if !force {
                    puts(out, "rm: cannot remove '");
                    putb(out, disp);
                    puts(out, "': No such file or directory\n");
                    status = 1;
                }
            }
            Some(st) if st.mode == fs::MODE_DIR && !recursive => {
                if dir_ok {
                    if fs::unlink(ap) {
                        if verbose {
                            puts(out, "removed directory '");
                            putb(out, disp);
                            puts(out, "'\n");
                        }
                    } else {
                        puts(out, "rm: cannot remove '");
                        putb(out, disp);
                        puts(out, "': Directory not empty\n");
                        status = 1;
                    }
                } else {
                    puts(out, "rm: cannot remove '");
                    putb(out, disp);
                    puts(out, "': Is a directory\n");
                    status = 1;
                }
            }
            _ => {
                if recursive {
                    remove_recursive("rm", shell, ap, disp, out, &mut status, verbose);
                } else if fs::unlink(ap) {
                    if verbose {
                        puts(out, "removed '");
                        putb(out, disp);
                        puts(out, "'\n");
                    }
                } else if !force {
                    puts(out, "rm: cannot remove '");
                    putb(out, disp);
                    puts(out, "': Operation not permitted\n");
                    status = 1;
                }
            }
        }
    }
    status
}

const RMDIR_HELP: &str = r#"Usage: rmdir [OPTION]... DIRECTORY...
Remove the DIRECTORY(ies), if they are empty.

      --ignore-fail-on-non-empty
                  ignore each failure that is solely because a directory
                    is non-empty
  -p, --parents   remove DIRECTORY and its ancestors; e.g., 'rmdir -p a/b/c' is
                    similar to 'rmdir a/b/c a/b a'
  -v, --verbose   output a diagnostic for every directory processed
      --help     display this help and exit
      --version  output version information and exit

GNU coreutils online help: <https://www.gnu.org/software/coreutils/>
Report any translation bugs to <https://translationproject.org/team/>
Full documentation <https://www.gnu.org/software/coreutils/rmdir>
or available locally via: info '(coreutils) rmdir invocation'
"#;

/// A regular file in an ancestor makes rmdir's probe fail with ENOTDIR,
/// while the kernel service may flatten both cases to ENOENT.
fn rmdir_has_file_prefix(ap: &str) -> bool {
    let bytes = ap.as_bytes();
    let mut i = 1usize;
    while i < bytes.len() {
        if bytes[i] == b'/' {
            if let Some(st) = fs::stat(&ap[..i]) {
                if st.mode != fs::MODE_DIR {
                    return true;
                }
            }
        }
        i += 1;
    }
    false
}

fn rmdir_reason(rc: i64, ap: &str) -> &'static str {
    if rc == sys::SVC_ENOENT {
        if rmdir_has_file_prefix(ap) {
            return "Not a directory";
        }
        return "No such file or directory";
    }
    if rc == sys::SVC_ENOTDIR {
        return "Not a directory";
    }
    if rc == sys::SVC_ENOTEMPTY {
        return "Directory not empty";
    }
    if rc == sys::SVC_EACCES || rc == sys::SVC_EPERM {
        return "Permission denied";
    }
    if rc == sys::SVC_EEXIST {
        return "File exists";
    }
    "No such file or directory"
}

fn cmd_rmdir(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    /* GNU coreutils 8.32 option scanning: --path is getopt_long's hidden
     * equivalent of --parents (same semantic id, so prefixes matching both
     * are accepted rather than reported ambiguous), while empty prefixes
     * (`--=`, `--=x`) list both in the ambiguity candidates. */
    let mut parents = false;
    let mut ignore_nonempty = false;
    let mut verbose = false;
    let mut paths: [&[u8]; MAX_ARGS] = [&[]; MAX_ARGS];
    let mut pc = 0usize;
    let mut opts_done = false;
    let opts_tbl: [(&[u8], u8); 6] = [
        (b"ignore-fail-on-non-empty", 1),
        (b"path", 2),
        (b"parents", 2),
        (b"verbose", 3),
        (b"help", 4),
        (b"version", 5),
    ];
    let mut k = 1usize;
    while k < cmd.argc {
        let a = cmd.argv[k];
        if !opts_done && a == b"--" {
            opts_done = true;
            k += 1;
            continue;
        }
        if !opts_done && a.len() > 2 && a[0] == b'-' && a[1] == b'-' {
            let body = &a[2..];
            let eq_at = body.iter().position(|&c| c == b'=');
            let key: &[u8] = match eq_at { Some(q) => &body[..q], None => body };
            let mut exact_id: Option<u8> = None;
            let mut first_id: Option<u8> = None;
            let mut uniq = [0u8; 6];
            let mut nuniq = 0usize;
            let mut ti = 0usize;
            while ti < opts_tbl.len() {
                let (name, id) = opts_tbl[ti];
                if name.starts_with(key) {
                    if name.len() == key.len() {
                        exact_id = Some(id);
                    }
                    let mut seen = false;
                    let mut qi = 0usize;
                    while qi < nuniq {
                        if uniq[qi] == id {
                            seen = true;
                        }
                        qi += 1;
                    }
                    if !seen && nuniq < uniq.len() {
                        uniq[nuniq] = id;
                        nuniq += 1;
                    }
                    if first_id.is_none() {
                        first_id = Some(id);
                    }
                }
                ti += 1;
            }
            if nuniq == 0 {
                puts(out, "rmdir: unrecognized option '");
                putb(out, a);
                puts(out, "'\nTry 'rmdir --help' for more information.\n");
                return 1;
            }
            if exact_id.is_none() && nuniq > 1 {
                puts(out, "rmdir: option '");
                putb(out, a);
                puts(out, "' is ambiguous; possibilities:");
                let mut q = 0usize;
                while q < opts_tbl.len() {
                    let (name, _) = opts_tbl[q];
                    if name.starts_with(key) {
                        puts(out, " '--");
                        putb(out, name);
                        puts(out, "'");
                    }
                    q += 1;
                }
                puts(out, "\nTry 'rmdir --help' for more information.\n");
                return 1;
            }
            let id = exact_id.or(first_id).unwrap();
            let canon: &[u8] = match id {
                1 => b"ignore-fail-on-non-empty",
                2 => b"parents",
                3 => b"verbose",
                4 => b"help",
                _ => b"version",
            };
            if eq_at.is_some() {
                puts(out, "rmdir: option '--");
                putb(out, canon);
                puts(out, "' doesn't allow an argument\nTry 'rmdir --help' for more information.\n");
                return 1;
            }
            match id {
                1 => ignore_nonempty = true,
                2 => parents = true,
                3 => verbose = true,
                4 => {
                    out.write(RMDIR_HELP.as_bytes());
                    return 0;
                }
                _ => {
                    puts(out, "rmdir (Novus OS nsh) 1.0\n");
                    return 0;
                }
            }
            k += 1;
            continue;
        }
        if !opts_done && a.len() > 1 && a[0] == b'-' && a != b"-" {
            let mut j = 1usize;
            while j < a.len() {
                match a[j] {
                    b'p' => parents = true,
                    b'v' => verbose = true,
                    ch => {
                        puts(out, "rmdir: invalid option -- '");
                        putc(out, ch);
                        puts(out, "'\nTry 'rmdir --help' for more information.\n");
                        return 1;
                    }
                }
                j += 1;
            }
            k += 1;
            continue;
        }
        if pc < MAX_ARGS {
            paths[pc] = a;
            pc += 1;
        }
        k += 1;
    }
    if pc == 0 {
        puts(out, "rmdir: missing operand\nTry 'rmdir --help' for more information.\n");
        return 1;
    }
    let mut status = 0;
    for pi in 0..pc {
        let mut arg = paths[pi];
        if arg.is_empty() {
            puts(out, "rmdir: failed to remove '': No such file or directory\n");
            status = 1;
            continue;
        }
        let mut first_component = true;
        loop {
            if arg == b"." || arg == b".." {
                puts(out, "rmdir: refusing to remove '.' or '..' directory: skipping ");
                putb(out, arg);
                putc(out, b'\n');
                status = 1;
                break;
            }
            let mut abs = [0u8; PATH_MAX];
            let n = shell.abs_path(arg, &mut abs);
            if n == 0 {
                puts(out, "rmdir: path too long\n");
                status = 1;
                break;
            }
            let ap = to_str(&abs[..n]);
            if verbose {
                puts(out, "rmdir: removing directory, '");
                putb(out, arg);
                puts(out, "'\n");
            }
            let rc = fs::rmdir(ap);
            if rc != 0 {
                if !(ignore_nonempty && rc == sys::SVC_ENOTEMPTY) {
                    if first_component {
                        puts(out, "rmdir: failed to remove '");
                    } else {
                        puts(out, "rmdir: failed to remove directory '");
                    }
                    putb(out, arg);
                    puts(out, "': ");
                    puts(out, rmdir_reason(rc, ap));
                    putc(out, b'\n');
                    status = 1;
                }
                break;
            }
            if !parents {
                break;
            }
            first_component = false;
            /* -p walks up: drop the last component and try its parent, which
             * stops as soon as one of them is not empty (or missing). */
            let mut cut = arg.len();
            while cut > 0 && arg[cut - 1] == b'/' {
                cut -= 1;
            }
            let mut slash = cut;
            while slash > 0 && arg[slash - 1] != b'/' {
                slash -= 1;
            }
            if slash == 0 {
                break;
            }
            let mut end = slash;
            while end > 0 && arg[end - 1] == b'/' {
                end -= 1;
            }
            if end == 0 {
                break;
            }
            arg = &arg[..end];
        }
    }
    status
}

/// True when `child` is `parent` itself or lies underneath it. Both paths are
/// canonical absolute paths (path::normalize has folded "." and ".." and drops
/// trailing slashes), so a prefix test on whole segments is exact: "/a/bc"
/// must not count as being inside "/a/b".
fn path_within(child: &str, parent: &str) -> bool {
    let p = parent.trim_end_matches('/');
    if p.is_empty() {
        /* The root: every absolute path is inside it. */
        return true;
    }
    if child == p {
        return true;
    }
    let cb = child.as_bytes();
    let pb = p.as_bytes();
    cb.len() > pb.len() && cb.starts_with(pb) && cb[pb.len()] == b'/'
}

/* `prog` is the command that owns the message: `cp` copies, and `mv` reuses
 * the same walk when a move has to be emulated (cross-mount, or a back end
 * without rename), so a failure there must not be reported as `cp:`. */
#[derive(Clone, Copy, Default)]
struct CopyOpts {
    noclobber: bool,
    verbose: bool,
}

fn copy_file(prog: &str, _shell: &Shell, src: &str, dst: &str,
             src_disp: &[u8], dst_disp: &[u8], opts: CopyOpts,
             out: &mut dyn Sink, status: &mut i32) {
    let fd = match fs::open(src, false) {
        Some(f) => f,
        None => {
            puts(out, prog);
            puts(out, ": cannot open for read: ");
            putb(out, src.as_bytes());
            putc(out, b'\n');
            *status = 1;
            return;
        }
    };
    /* GNU cp checks that the source exists even under -n (`cp -n missing
     * existing` reports the missing source), but an existing destination is
     * then left untouched and reported as success. The source descriptor is
     * already open, so close it before returning. Checking -n before the
     * same-file test also matches `cp -n a a` (success, not an error). */
    if opts.noclobber && fs::stat(dst).is_some() {
        fs::close(fd);
        return;
    }
    if src == dst {
        fs::close(fd);
        puts(out, prog);
        puts(out, ": '");
        putb(out, src_disp);
        puts(out, "' and '");
        putb(out, dst_disp);
        puts(out, "' are the same file\n");
        *status = 1;
        return;
    }
    /* Stream the file through a fixed buffer. This used to read once into a
     * single 4 KiB buffer and write that: `cp` copied the first block of any
     * larger file and reported success, which is silent data loss on a
     * command people trust to make a backup. Both descriptors are closed on
     * every path - the shell lives for the whole session and the kernel's
     * table holds 16 of them. */
    /* Refuse to overwrite if the destination cannot be removed. Otherwise
     * an open inode may be partially overwritten and then fail cleanup. */
    if fs::stat(dst).is_some() && !fs::unlink(dst) {
        fs::close(fd);
        puts(out, prog);
        puts(out, ": cannot replace destination: ");
        putb(out, dst.as_bytes());
        putc(out, 10);
        *status = 1;
        return;
    }
    let d_fd = match fs::openat(fs::AT_FDCWD, dst, fs::O_WRONLY | fs::O_CREAT | fs::O_EXCL) {
        Ok(f) => f,
        Err(_) => {
            fs::close(fd);
            puts(out, prog);
            puts(out, ": cannot create: ");
            putb(out, dst.as_bytes());
            putc(out, b'\n');
            *status = 1;
            return;
        }
    };
    let mut buf = [0u8; fs::IO_MAX];
    let mut error = 0;

    loop {
        let n = fs::read(fd, &mut buf);
        if n < 0 {
            error = n;
            break;
        }
        if n == 0 {
            break;
        }
        if let Err(code) = fs::write_all_result(d_fd, &buf[..n as usize]) {
            error = code;
            break;
        }
    }
    fs::close(fd);
    fs::close(d_fd);
    if error < 0 {
        *status = 1;
        puts(out, prog);
        puts(out, if error == crate::sys::SVC_ENOSPC { ": no space left on device: " }
                  else if error == crate::sys::SVC_EFBIG { ": file too large: " }
                  else { ": copy failed: " });
        putb(out, dst.as_bytes());
        putc(out, b'\n');
        let _ = fs::unlink(dst);
    } else if opts.verbose {
        putc(out, b'\'');
        putb(out, src_disp);
        puts(out, "' -> '");
        putb(out, dst_disp);
        puts(out, "'\n");
    }
}

fn copy_recursive(prog: &str, shell: &Shell, src_ap: &str, src_path: &[u8], dst_ap: &str, dst_path: &[u8], opts: CopyOpts, out: &mut dyn Sink, status: &mut i32) {
    match fs::stat(src_ap) {
        None => {
            dir_error(out, prog, src_path, "cannot stat source");
            *status = 1;
        }
        Some(st) if st.mode == fs::MODE_DIR => {
            match fs::stat(dst_ap) {
                Some(dst_st) => {
                    /* A directory source cannot be merged into a plain file;
                     * descending would join child names onto that file and
                     * fail with confusing errors after pretending the
                     * destination was acceptable. */
                    if dst_st.mode != fs::MODE_DIR {
                        puts(out, prog);
                        puts(out, ": cannot overwrite non-directory '");
                        putb(out, dst_path);
                        puts(out, "' with directory '");
                        putb(out, src_path);
                        puts(out, "'\n");
                        *status = 1;
                        return;
                    }
                }
                None => {
                    if !fs::mkdir(dst_ap) {
                        puts(out, prog);
                        puts(out, ": cannot create directory: ");
                        putb(out, dst_path);
                        putc(out, b'\n');
                        *status = 1;
                        return;
                    }
                    if opts.verbose {
                        putc(out, b'\'');
                        putb(out, src_path);
                        puts(out, "' -> '");
                        putb(out, dst_path);
                        puts(out, "'\n");
                    }
                }
            }
            let mut index = 0usize;
            loop {
                let e = match dir_entry_at(src_ap, index) {
                    DirPick::Entry(e) => e,
                    DirPick::End => break,
                    DirPick::Unopenable => {
                        dir_error(out, prog, src_path, "cannot open directory");
                        *status = 1;
                        return;
                    }
                    DirPick::Unreadable => {
                        dir_error(out, prog, src_path, "cannot read directory");
                        *status = 1;
                        return;
                    }
                };
                if is_dot_entry(e.name()) {
                    index += 1;
                    continue;
                }
                {
                    let nm = e.name();
                    let mut csrc = [0u8; PATH_MAX];
                    let cl = join_path(src_path, nm.as_bytes(), &mut csrc);
                    let mut csrc_abs = [0u8; PATH_MAX];
                    let cn = shell.abs_path(&csrc[..cl], &mut csrc_abs);
                    let cap = to_str(&csrc_abs[..cn]);
                    let mut cdst = [0u8; PATH_MAX];
                    let dl = join_path(dst_path, nm.as_bytes(), &mut cdst);
                    let mut cdst_abs = [0u8; PATH_MAX];
                    let dn = shell.abs_path(&cdst[..dl], &mut cdst_abs);
                    let dap = to_str(&cdst_abs[..dn]);
                    copy_recursive(prog, shell, cap, &csrc[..cl], dap, &cdst[..dl], opts, out, status);
                }
                index += 1;
            }
        }
        Some(_) => copy_file(prog, shell, src_ap, dst_ap, src_path, dst_path, opts, out, status),
    }
}

const CP_HELP: &str = r##"Usage: cp [OPTION]... [-T] SOURCE DEST
  or:  cp [OPTION]... SOURCE... DIRECTORY
  or:  cp [OPTION]... -t DIRECTORY SOURCE...
Copy SOURCE to DEST, or multiple SOURCE(s) to DIRECTORY.

Mandatory arguments to long options are mandatory for short options too.
  -a, --archive                same as -dR --preserve=all
      --attributes-only        don't copy the file data, just the attributes
      --backup[=CONTROL]       make a backup of each existing destination file
  -b                           like --backup but does not accept an argument
      --copy-contents          copy contents of special files when recursive
  -d                           same as --no-dereference --preserve=links
  -f, --force                  if an existing destination file cannot be
                                 opened, remove it and try again (this option
                                 is ignored when the -n option is also used)
  -i, --interactive            prompt before overwrite (overrides a previous -n
                                  option)
  -H                           follow command-line symbolic links in SOURCE
  -l, --link                   hard link files instead of copying
  -L, --dereference            always follow symbolic links in SOURCE
  -n, --no-clobber             do not overwrite an existing file (overrides
                                 a previous -i option)
  -P, --no-dereference         never follow symbolic links in SOURCE
  -p                           same as --preserve=mode,ownership,timestamps
      --preserve[=ATTR_LIST]   preserve the specified attributes (default:
                                 mode,ownership,timestamps), if possible
                                 additional attributes: context, links, xattr,
                                 all
      --no-preserve=ATTR_LIST  don't preserve the specified attributes
      --parents                use full source file name under DIRECTORY
  -R, -r, --recursive          copy directories recursively
      --reflink[=WHEN]         control clone/CoW copies. See below
      --remove-destination     remove each existing destination file before
                                 attempting to open it (contrast with --force)
      --sparse=WHEN            control creation of sparse files. See below
      --strip-trailing-slashes  remove any trailing slashes from each SOURCE
                                 argument
  -s, --symbolic-link          make symbolic links instead of copying
  -S, --suffix=SUFFIX          override the usual backup suffix
  -t, --target-directory=DIRECTORY  copy all SOURCE arguments into DIRECTORY
  -T, --no-target-directory    treat DEST as a normal file
  -u, --update                 copy only when the SOURCE file is newer
                                 than the destination file or when the
                                 destination file is missing
  -v, --verbose                explain what is being done
  -x, --one-file-system        stay on this file system
  -Z                           set SELinux security context of destination
                                 file to default type
      --context[=CTX]          like -Z, or if CTX is specified then set the
                                 SELinux or SMACK security context to CTX
      --help     display this help and exit
      --version  output version information and exit

By default, sparse SOURCE files are detected by a crude heuristic and the
corresponding DEST file is made sparse as well.  That is the behavior
selected by --sparse=auto.  Specify --sparse=always to create a sparse DEST
file whenever the SOURCE file contains a long enough sequence of zero bytes.
Use --sparse=never to inhibit creation of sparse files.

When --reflink[=always] is specified, perform a lightweight copy, where the
data blocks are copied only when modified.  If this is not possible the copy
fails, or if --reflink=auto is specified, fall back to a standard copy.
Use --reflink=never to ensure a standard copy is performed.

The backup suffix is '~', unless set with --suffix or SIMPLE_BACKUP_SUFFIX.
The version control method may be selected via the --backup option or through
the VERSION_CONTROL environment variable.  Here are the values:

  none, off       never make backups (even if --backup is given)
  numbered, t     make numbered backups
  existing, nil   numbered if numbered backups exist, simple otherwise
  simple, never   always make simple backups

As a special case, cp makes a backup of SOURCE when the force and backup
options are given and SOURCE and DEST are the same name for an existing,
regular file.

GNU coreutils online help: <https://www.gnu.org/software/coreutils/>
Report any translation bugs to <https://translationproject.org/team/>
Full documentation <https://www.gnu.org/software/coreutils/cp>
or available locally via: info '(coreutils) cp invocation'
"##;

fn cmd_cp(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    /* GNU coreutils 8.32 cp option table.  Implemented: -r/-R/-a, -n, -v,
     * -f (overwrite is native), -t/--target-directory, and the no-op
     * dereference/one-file-system switches (NovusFS has no symlinks or mount
     * crossings).  Metadata/interactive/backup options refuse explicitly. */
    const LONG: &[(&[u8], u8)] = &[
        (b"archive", 0), (b"attributes-only", 1), (b"backup", 2),
        (b"copy-contents", 3), (b"dereference", 4), (b"force", 5),
        (b"interactive", 6), (b"link", 7), (b"no-clobber", 8),
        (b"no-dereference", 9), (b"no-preserve", 10),
        (b"no-target-directory", 11), (b"one-file-system", 12),
        (b"parents", 13), (b"path", 14), (b"preserve", 15),
        (b"recursive", 16), (b"remove-destination", 17), (b"sparse", 18),
        (b"reflink", 19), (b"strip-trailing-slashes", 20), (b"suffix", 21),
        (b"symbolic-link", 22), (b"target-directory", 23), (b"update", 24),
        (b"verbose", 25), (b"context", 26), (b"help", 27), (b"version", 28),
    ];
    let mut recursive = false;
    let mut noclobber = false;
    let mut verbose = false;
    let mut target_dir: Option<&[u8]> = None;
    let mut args: [&[u8]; MAX_ARGS] = [&[]; MAX_ARGS];
    let mut ac = 0usize;
    let mut opts_done = false;
    let mut k = 1usize;
    while k < cmd.argc {
        let a = cmd.argv[k];
        if !opts_done && a == b"--" {
            opts_done = true;
            k += 1;
            continue;
        }
        if !opts_done && a.len() > 2 && a[0] == b'-' && a[1] == b'-' {
            let (id, val, name) = match long_opt_table("cp", a, LONG, out) {
                Ok(v) => v,
                Err(()) => return 1,
            };
            if val.is_some() && (id == 27 || id == 28) {
                return long_no_arg("cp", name, out);
            }
            match id {
                0 | 16 => recursive = true,
                4 | 5 | 9 | 12 | 20 | 26 => {}
                8 => noclobber = true,
                25 => verbose = true,
                23 => {
                    let td: &[u8];
                    if let Some(v) = val {
                        td = v;
                    } else if k + 1 < cmd.argc {
                        k += 1;
                        td = cmd.argv[k];
                    } else {
                        puts(out, "cp: option '--target-directory' requires an argument\nTry 'cp --help' for more information.\n");
                        return 1;
                    }
                    target_dir = Some(td);
                }
                27 => { out.write(CP_HELP.as_bytes()); return 0; }
                28 => { puts(out, "cp (Novus OS nsh) 1.0\n"); return 0; }
                _ => return unsupported_opt("cp", true, name, out),
            }
            k += 1;
            continue;
        }
        if !opts_done && a.len() > 1 && a[0] == b'-' && a != b"-" {
            let mut ci = 1usize;
            while ci < a.len() {
                let f = a[ci];
                ci += 1;
                match f {
                    b'r' | b'R' | b'a' => recursive = true,
                    b'n' => noclobber = true,
                    b'v' => verbose = true,
                    b'f' => {}
                    b'L' | b'H' | b'P' | b'x' | b'd' => {}
                    b't' => {
                        let val: &[u8];
                        if ci < a.len() {
                            val = &a[ci..];
                            ci = a.len();
                        } else if k + 1 < cmd.argc {
                            k += 1;
                            val = cmd.argv[k];
                        } else {
                            puts(out, "cp: option requires an argument -- 't'\nTry 'cp --help' for more information.\n");
                            return 1;
                        }
                        target_dir = Some(val);
                    }
                    b'i' | b'T' | b'p' | b's' | b'l' | b'u' | b'b' | b'S' | b'm' | b'Z' => {
                        return unsupported_opt("cp", false, &a[ci - 1..ci], out);
                    }
                    _ => {
                        puts(out, "cp: invalid option -- '");
                        putc(out, f);
                        puts(out, "'\nTry 'cp --help' for more information.\n");
                        return 1;
                    }
                }
            }
            k += 1;
            continue;
        }
        if ac < MAX_ARGS {
            args[ac] = a;
            ac += 1;
        }
        k += 1;
    }
    if let Some(td) = target_dir {
        if ac == 0 {
            puts(out, "cp: missing file operand\nTry 'cp --help' for more information.\n");
            return 1;
        }
        let mut tabs = [0u8; PATH_MAX];
        let tn = shell.abs_path(td, &mut tabs);
        let tap = to_str(&tabs[..tn]);
        match fs::stat(tap) {
            Some(st) if st.mode == fs::MODE_DIR => {}
            Some(_) => {
                puts(out, "cp: target '");
                putb(out, td);
                puts(out, "' is not a directory\n");
                return 1;
            }
            None => {
                puts(out, "cp: failed to access '");
                putb(out, td);
                puts(out, "': No such file or directory\n");
                return 1;
            }
        }
        if ac >= MAX_ARGS {
            puts(out, "cp: too many operands\n");
            return 1;
        }
        args[ac] = td;
        ac += 1;
    }
    let copts = CopyOpts { noclobber, verbose };
    if ac < 2 {
        if ac == 0 {
            puts(out, "cp: missing file operand\n");
        } else {
            puts(out, "cp: missing destination file operand after '");
            putb(out, args[0]);
            puts(out, "'\n");
        }
        puts(out, "Try 'cp --help' for more information.\n");
        return 1;
    }
    let dest = args[ac - 1];
    if dest.is_empty() {
        puts(out, "cp: cannot create regular file '': No such file or directory\n");
        return 1;
    }
    let mut dabs = [0u8; PATH_MAX];
    let dn = shell.abs_path(dest, &mut dabs);
    let dest_is_dir = fs::stat(to_str(&dabs[..dn]))
        .map(|s| s.mode == fs::MODE_DIR)
        .unwrap_or(false);
    if ac > 2 && !dest_is_dir {
        puts(out, "cp: target '");
        putb(out, dest);
        puts(out, "' is not a directory\n");
        return 1;
    }
    let mut status = 0;
    for k in 0..ac - 1 {
        let disp = args[k];
        if disp.is_empty() {
            puts(out, "cp: cannot stat '': No such file or directory\n");
            status = 1;
            continue;
        }
        let mut sabs = [0u8; PATH_MAX];
        let sn = shell.abs_path(disp, &mut sabs);
        let sap = to_str(&sabs[..sn]);
        let sstat = fs::stat(sap);
        if sstat.is_none() {
            puts(out, "cp: cannot stat '");
            putb(out, disp);
            puts(out, "': No such file or directory\n");
            status = 1;
            continue;
        }
        let src_is_dir = sstat.map(|s| s.mode == fs::MODE_DIR).unwrap_or(false);
        if src_is_dir && !recursive {
            puts(out, "cp: -r not specified; omitting directory '");
            putb(out, disp);
            puts(out, "'\n");
            status = 1;
            continue;
        }
        let mut cdst = [0u8; PATH_MAX];
        let mut cdst_abs = [0u8; PATH_MAX];
        let dap_str;
        let dpath;
        if dest_is_dir {
            let nm = source_leaf(disp);
            let cdn = join_path(dest, nm, &mut cdst);
            let cn = shell.abs_path(&cdst[..cdn], &mut cdst_abs);
            dap_str = to_str(&cdst_abs[..cn]);
            dpath = &cdst[..cdn];
        } else {
            dap_str = to_str(&dabs[..dn]);
            dpath = dest;
        }
        if recursive {
            if src_is_dir && path_within(dap_str, sap) {
                puts(out, "cp: cannot copy a directory, '");
                putb(out, disp);
                puts(out, "', into itself, '");
                putb(out, dpath);
                puts(out, "'\n");
                status = 1;
                continue;
            }
            copy_recursive("cp", shell, sap, disp, dap_str, dpath, copts, out, &mut status);
        } else {
            copy_file("cp", shell, sap, dap_str, disp, dpath, copts, out, &mut status);
        }
    }
    status
}

/* A move the rename syscall cannot perform: the two paths live on different
 * mounts (the kernel answers EXDEV), or the owning back end has no rename
 * operation at all (ENOTSUP). Both are real moves
 * the user asked for, so do what mv(1) does: copy the contents, then drop the
 * source - and drop the source only once the copy is complete, so a failure
 * half way leaves the original where it was. */
fn move_by_copy(shell: &Shell, src_ap: &str, src_disp: &[u8], dst_ap: &str, out: &mut dyn Sink) -> bool {
    let is_dir = fs::stat(src_ap).map(|s| s.mode == fs::MODE_DIR).unwrap_or(false);
    if is_dir && path_within(dst_ap, src_ap) {
        puts(out, "mv: cannot move '");
        putb(out, src_disp);
        puts(out, "' into a subdirectory of itself, '");
        putb(out, dst_ap.as_bytes());
        puts(out, "'\n");
        return false;
    }
    let mut bad = 0i32;
    let copts = CopyOpts::default();
    if is_dir {
        copy_recursive("mv", shell, src_ap, src_disp, dst_ap, dst_ap.as_bytes(), copts, out, &mut bad);
    } else {
        copy_file("mv", shell, src_ap, dst_ap, src_disp, dst_ap.as_bytes(), copts, out, &mut bad);
    }
    if bad != 0 {
        return false;
    }
    if is_dir {
        remove_recursive("mv", shell, src_ap, src_disp, out, &mut bad, false);
        return bad == 0;
    }
    if !fs::unlink(src_ap) {
        puts(out, "mv: cannot remove source: ");
        putb(out, src_disp);
        putc(out, b'\n');
        return false;
    }
    true
}

const LN_HELP: &str = r##"Usage: ln [OPTION]... [-T] TARGET LINK_NAME
  or:  ln [OPTION]... TARGET
  or:  ln [OPTION]... TARGET... DIRECTORY
  or:  ln [OPTION]... -t DIRECTORY TARGET...
In the 1st form, create a link to TARGET with the name LINK_NAME.
In the 2nd form, create a link to TARGET in the current directory.
In the 3rd and 4th forms, create links to each TARGET in DIRECTORY.
Create hard links by default, symbolic links with --symbolic.
By default, each destination (name of new link) should not already exist.
When creating hard links, each TARGET must exist.  Symbolic links
can hold arbitrary text; if later resolved, a relative link is
interpreted in relation to its parent directory.

Mandatory arguments to long options are mandatory for short options too.
      --backup[=CONTROL]      make a backup of each existing destination file
  -b                          like --backup but does not accept an argument
  -d, -F, --directory         allow the superuser to attempt to hard link
                                directories (note: will probably fail due to
                                system restrictions, even for the superuser)
  -f, --force                 remove existing destination files
  -i, --interactive           prompt whether to remove destinations
  -L, --logical               dereference TARGETs that are symbolic links
  -n, --no-dereference        treat LINK_NAME as a normal file if
                                it is a symbolic link to a directory
  -P, --physical              make hard links directly to symbolic links
  -r, --relative              create symbolic links relative to link location
  -s, --symbolic              make symbolic links instead of hard links
  -S, --suffix=SUFFIX         override the usual backup suffix
  -t, --target-directory=DIRECTORY  specify the DIRECTORY in which to create
                                the links
  -T, --no-target-directory   treat LINK_NAME as a normal file always
  -v, --verbose               print name of each linked file
      --help     display this help and exit
      --version  output version information and exit

The backup suffix is '~', unless set with --suffix or SIMPLE_BACKUP_SUFFIX.
The version control method may be selected via the --backup option or through
the VERSION_CONTROL environment variable.  Here are the values:

  none, off       never make backups (even if --backup is given)
  numbered, t     make numbered backups
  existing, nil   numbered if numbered backups exist, simple otherwise
  simple, never   always make simple backups

Using -s ignores -L and -P.  Otherwise, the last option specified controls
behavior when a TARGET is a symbolic link, defaulting to -P.

GNU coreutils online help: <https://www.gnu.org/software/coreutils/>
Report any translation bugs to <https://translationproject.org/team/>
Full documentation <https://www.gnu.org/software/coreutils/ln>
or available locally via: info '(coreutils) ln invocation'
"##;

fn cmd_ln(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    /* GNU coreutils 8.32 ln option table. NovusFS supports both hard links
     * and symbolic links (-s/--symbolic); -r/--relative still refuses
     * explicitly, as do the metadata/backup switches. Implemented: -s, -f,
     * -v, -n (no symlinks to dereference), -d/-F/-L/-P (compat no-ops), -T,
     * -t and multiple TARGET... DIRECTORY forms. */
    const LONG: &[(&[u8], u8)] = &[
        (b"backup", 0), (b"directory", 1), (b"no-dereference", 2),
        (b"no-target-directory", 3), (b"force", 4), (b"interactive", 5),
        (b"suffix", 6), (b"target-directory", 7), (b"logical", 8),
        (b"physical", 9), (b"relative", 10), (b"symbolic", 11),
        (b"verbose", 12), (b"help", 13), (b"version", 14),
    ];
    let mut force = false;
    let mut verbose = false;
    let mut no_target_dir = false;
    let mut symbolic = false;
    let mut target_dir: Option<&[u8]> = None;
    let mut args: [&[u8]; MAX_ARGS] = [&[]; MAX_ARGS];
    let mut ac = 0usize;
    let mut opts_done = false;
    let mut k = 1usize;
    while k < cmd.argc {
        let a = cmd.argv[k];
        if !opts_done && a == b"--" {
            opts_done = true;
            k += 1;
            continue;
        }
        if !opts_done && a.len() > 2 && a[0] == b'-' && a[1] == b'-' {
            let (id, val, name) = match long_opt_table("ln", a, LONG, out) {
                Ok(v) => v,
                Err(()) => return 1,
            };
            if val.is_some() && (id == 13 || id == 14) {
                return long_no_arg("ln", name, out);
            }
            match id {
                1 | 2 | 8 | 9 => {}
                3 => no_target_dir = true,
                4 => force = true,
                7 => {
                    let td: &[u8];
                    if let Some(v) = val {
                        td = v;
                    } else if k + 1 < cmd.argc {
                        k += 1;
                        td = cmd.argv[k];
                    } else {
                        puts(out, "ln: option '--target-directory' requires an argument\nTry 'ln --help' for more information.\n");
                        return 1;
                    }
                    target_dir = Some(td);
                }
                12 => verbose = true,
                11 => symbolic = true,
                13 => { out.write(LN_HELP.as_bytes()); return 0; }
                14 => { puts(out, "ln (Novus OS nsh) 1.0\n"); return 0; }
                _ => return unsupported_opt("ln", true, name, out),
            }
            k += 1;
            continue;
        }
        if !opts_done && a.len() > 1 && a[0] == b'-' && a != b"-" {
            let mut ci = 1usize;
            while ci < a.len() {
                let f = a[ci];
                ci += 1;
                match f {
                    b'f' => force = true,
                    b'v' => verbose = true,
                    b's' => symbolic = true,
                    b'n' | b'd' | b'F' | b'L' | b'P' => {}
                    b'T' => no_target_dir = true,
                    b't' => {
                        let val: &[u8];
                        if ci < a.len() {
                            val = &a[ci..];
                            ci = a.len();
                        } else if k + 1 < cmd.argc {
                            k += 1;
                            val = cmd.argv[k];
                        } else {
                            puts(out, "ln: option requires an argument -- 't'\nTry 'ln --help' for more information.\n");
                            return 1;
                        }
                        target_dir = Some(val);
                    }
                    b'r' | b'i' | b'b' | b'S' => {
                        return unsupported_opt("ln", false, &a[ci - 1..ci], out);
                    }
                    _ => {
                        puts(out, "ln: invalid option -- '");
                        putc(out, f);
                        puts(out, "'\nTry 'ln --help' for more information.\n");
                        return 1;
                    }
                }
            }
            k += 1;
            continue;
        }
        if ac < MAX_ARGS {
            args[ac] = a;
            ac += 1;
        }
        k += 1;
    }
    if no_target_dir && target_dir.is_some() {
        puts(out, "ln: --target-directory and --no-target-directory are mutually exclusive\n");
        return 1;
    }
    if ac == 0 && target_dir.is_none() {
        puts(out, "ln: missing file operand\nTry 'ln --help' for more information.\n");
        return 1;
    }
    if target_dir.is_some() && ac == 0 {
        puts(out, "ln: missing file operand\nTry 'ln --help' for more information.\n");
        return 1;
    }
    if no_target_dir {
        if ac == 1 {
            puts(out, "ln: missing destination file operand after '");
            putb(out, args[0]);
            puts(out, "'\nTry 'ln --help' for more information.\n");
            return 1;
        }
        if ac > 2 {
            puts(out, "ln: extra operand '");
            putb(out, args[2]);
            puts(out, "'\nTry 'ln --help' for more information.\n");
            return 1;
        }
    }
    let mut single_buf = [0u8; PATH_MAX];
    let mut single_len = 0usize;
    let mut dir_target: Option<&[u8]> = target_dir;
    let mut literal_dst: Option<&[u8]> = None;
    let nsrc: usize;
    if dir_target.is_none() {
        if no_target_dir {
            nsrc = 1;
            literal_dst = Some(args[1]);
        } else if ac == 1 {
            let leaf = source_leaf(args[0]);
            if leaf.is_empty() || leaf.len() + 2 > PATH_MAX {
                puts(out, "ln: missing file operand\nTry 'ln --help' for more information.\n");
                return 1;
            }
            single_buf[0] = b'.';
            single_buf[1] = b'/';
            single_buf[2..2 + leaf.len()].copy_from_slice(leaf);
            single_len = 2 + leaf.len();
            nsrc = 1;
        } else if ac == 2 {
            let mut dabs = [0u8; PATH_MAX];
            let dn = shell.abs_path(args[1], &mut dabs);
            let dest_is_dir = fs::stat(to_str(&dabs[..dn]))
                .map(|s| s.mode == fs::MODE_DIR)
                .unwrap_or(false);
            if dest_is_dir {
                dir_target = Some(args[1]);
                nsrc = 1;
            } else {
                literal_dst = Some(args[1]);
                nsrc = 1;
            }
        } else {
            let last = args[ac - 1];
            let mut dabs = [0u8; PATH_MAX];
            let dn = shell.abs_path(last, &mut dabs);
            let dest_is_dir = fs::stat(to_str(&dabs[..dn]))
                .map(|s| s.mode == fs::MODE_DIR)
                .unwrap_or(false);
            if !dest_is_dir {
                puts(out, "ln: target '");
                putb(out, last);
                puts(out, "': No such file or directory\n");
                return 1;
            }
            dir_target = Some(last);
            nsrc = ac - 1;
        }
    } else {
        nsrc = ac;
    }
    if let Some(td) = dir_target {
        let mut tabs = [0u8; PATH_MAX];
        let tn = shell.abs_path(td, &mut tabs);
        let tap = to_str(&tabs[..tn]);
        match fs::stat(tap) {
            Some(st) if st.mode == fs::MODE_DIR => {}
            Some(_) => {
                puts(out, "ln: target '");
                putb(out, td);
                puts(out, "': No such file or directory\n");
                return 1;
            }
            None => {
                puts(out, "ln: failed to access '");
                putb(out, td);
                puts(out, "': No such file or directory\n");
                return 1;
            }
        }
    }
    let mut status = 0;
    let mut si = 0usize;
    while si < nsrc {
        let src = args[si];
        if src.is_empty() {
            puts(out, "ln: failed to access '': No such file or directory\n");
            status = 1;
            si += 1;
            continue;
        }
        let mut to = [0u8; PATH_MAX];
        let mut tdisp = [0u8; PATH_MAX];
        let (tn, tdlen) = if let Some(td) = dir_target {
            let leaf = source_leaf(src);
            let mut dabs = [0u8; PATH_MAX];
            let dn = shell.abs_path(td, &mut dabs);
            let n = join_path(&dabs[..dn], leaf, &mut to);
            let dl = join_path(td, leaf, &mut tdisp);
            (n, dl)
        } else if single_len != 0 {
            let d: &[u8] = &single_buf[..single_len];
            let dn = shell.abs_path(d, &mut to);
            let dl = d.len().min(PATH_MAX);
            tdisp[..dl].copy_from_slice(&d[..dl]);
            (dn, dl)
        } else {
            let d = literal_dst.unwrap_or(b"");
            if d.is_empty() {
                puts(out, "ln: failed to create hard link '' => '");
                putb(out, src);
                puts(out, "': No such file or directory\n");
                status = 1;
                si += 1;
                continue;
            }
            let dn = shell.abs_path(d, &mut to);
            let dl = d.len().min(PATH_MAX);
            tdisp[..dl].copy_from_slice(&d[..dl]);
            (dn, dl)
        };
        let mut from = [0u8; PATH_MAX];
        let f = shell.abs_path(src, &mut from);
        let src_ap = to_str(&from[..f]);
        if !symbolic && fs::lstat(src_ap).is_none() {
            puts(out, "ln: failed to access '");
            putb(out, src);
            puts(out, "': No such file or directory\n");
            status = 1;
            si += 1;
            continue;
        }
        let dst_ap = to_str(&to[..tn]);
        if fs::lstat(dst_ap).is_some() {
            if !force {
                puts(out, "ln: failed to create ");
                puts(out, if symbolic { "symbolic link '" } else { "hard link '" });
                putb(out, &tdisp[..tdlen]);
                puts(out, "': File exists\n");
                status = 1;
                si += 1;
                continue;
            }
            if dst_ap == src_ap {
                puts(out, "ln: '");
                putb(out, src);
                puts(out, "' and '");
                putb(out, &tdisp[..tdlen]);
                puts(out, "' are the same file\n");
                status = 1;
                si += 1;
                continue;
            }
            let _ = fs::unlink(dst_ap);
        }
        let rc = if symbolic {
            fs::symlink(to_str(src), dst_ap)
        } else {
            fs::link(src_ap, dst_ap)
        };
        if rc == 0 {
            if verbose {
                putc(out, b'\'');
                putb(out, &tdisp[..tdlen]);
                puts(out, if symbolic { "' -> '" } else { "' => '" });
                putb(out, src);
                puts(out, "'\n");
            }
        } else {
            puts(out, "ln: failed to create ");
            puts(out, if symbolic { "symbolic link '" } else { "hard link '" });
            putb(out, &tdisp[..tdlen]);
            puts(out, "': ");
            puts(out, sys::svc_error_name(rc));
            putc(out, b'\n');
            status = 1;
        }
        si += 1;
    }
    status
}

const MV_HELP: &str = r##"Usage: mv [OPTION]... [-T] SOURCE DEST
  or:  mv [OPTION]... SOURCE... DIRECTORY
  or:  mv [OPTION]... -t DIRECTORY SOURCE...
Rename SOURCE to DEST, or move SOURCE(s) to DIRECTORY.

Mandatory arguments to long options are mandatory for short options too.
      --backup[=CONTROL]       make a backup of each existing destination file
  -b                           like --backup but does not accept an argument
  -f, --force                  do not prompt before overwriting
  -i, --interactive            prompt before overwrite
  -n, --no-clobber             do not overwrite an existing file
If you specify more than one of -i, -f, -n, only the final one takes effect.
      --strip-trailing-slashes  remove any trailing slashes from each SOURCE
                                 argument
  -S, --suffix=SUFFIX          override the usual backup suffix
  -t, --target-directory=DIRECTORY  move all SOURCE arguments into DIRECTORY
  -T, --no-target-directory    treat DEST as a normal file
  -u, --update                 move only when the SOURCE file is newer
                                 than the destination file or when the
                                 destination file is missing
  -v, --verbose                explain what is being done
  -Z, --context                set SELinux security context of destination
                                 file to default type
      --help     display this help and exit
      --version  output version information and exit

The backup suffix is '~', unless set with --suffix or SIMPLE_BACKUP_SUFFIX.
The version control method may be selected via the --backup option or through
the VERSION_CONTROL environment variable.  Here are the values:

  none, off       never make backups (even if --backup is given)
  numbered, t     make numbered backups
  existing, nil   numbered if numbered backups exist, simple otherwise
  simple, never   always make simple backups

GNU coreutils online help: <https://www.gnu.org/software/coreutils/>
Report any translation bugs to <https://translationproject.org/team/>
Full documentation <https://www.gnu.org/software/coreutils/mv>
or available locally via: info '(coreutils) mv invocation'
"##;

fn cmd_mv(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    /* GNU coreutils 8.32 mv option table.  Implemented: -f (rename replaces
     * natively), -n, -v, -t/--target-directory, --strip-trailing-slashes and
     * --context (compat).  Interactive/backup/update involve prompting or
     * metadata this shell lacks, so they refuse explicitly. */
    const LONG: &[(&[u8], u8)] = &[
        (b"backup", 0), (b"context", 1), (b"force", 2), (b"interactive", 3),
        (b"no-clobber", 4), (b"no-target-directory", 5),
        (b"strip-trailing-slashes", 6), (b"suffix", 7),
        (b"target-directory", 8), (b"update", 9), (b"verbose", 10),
        (b"help", 11), (b"version", 12),
    ];
    let mut noclobber = false;
    let mut verbose = false;
    let mut target_dir: Option<&[u8]> = None;
    let mut args: [&[u8]; MAX_ARGS] = [&[]; MAX_ARGS];
    let mut ac = 0usize;
    let mut opts_done = false;
    let mut k = 1usize;
    while k < cmd.argc {
        let a = cmd.argv[k];
        if !opts_done && a == b"--" {
            opts_done = true;
            k += 1;
            continue;
        }
        if !opts_done && a.len() > 2 && a[0] == b'-' && a[1] == b'-' {
            let (id, val, name) = match long_opt_table("mv", a, LONG, out) {
                Ok(v) => v,
                Err(()) => return 1,
            };
            if val.is_some() && (id == 11 || id == 12) {
                return long_no_arg("mv", name, out);
            }
            match id {
                1 | 2 | 6 => {}
                4 => noclobber = true,
                10 => verbose = true,
                8 => {
                    let td: &[u8];
                    if let Some(v) = val {
                        td = v;
                    } else if k + 1 < cmd.argc {
                        k += 1;
                        td = cmd.argv[k];
                    } else {
                        puts(out, "mv: option '--target-directory' requires an argument\nTry 'mv --help' for more information.\n");
                        return 1;
                    }
                    target_dir = Some(td);
                }
                11 => { out.write(MV_HELP.as_bytes()); return 0; }
                12 => { puts(out, "mv (Novus OS nsh) 1.0\n"); return 0; }
                _ => return unsupported_opt("mv", true, name, out),
            }
            k += 1;
            continue;
        }
        if !opts_done && a.len() > 1 && a[0] == b'-' && a != b"-" {
            let mut ci = 1usize;
            while ci < a.len() {
                let f = a[ci];
                ci += 1;
                match f {
                    b'f' => {}
                    b'n' => noclobber = true,
                    b'v' => verbose = true,
                    b'Z' => {}
                    b't' => {
                        let val: &[u8];
                        if ci < a.len() {
                            val = &a[ci..];
                            ci = a.len();
                        } else if k + 1 < cmd.argc {
                            k += 1;
                            val = cmd.argv[k];
                        } else {
                            puts(out, "mv: option requires an argument -- 't'\nTry 'mv --help' for more information.\n");
                            return 1;
                        }
                        target_dir = Some(val);
                    }
                    b'i' | b'T' | b'b' | b'S' | b'u' => {
                        return unsupported_opt("mv", false, &a[ci - 1..ci], out);
                    }
                    _ => {
                        puts(out, "mv: invalid option -- '");
                        putc(out, f);
                        puts(out, "'\nTry 'mv --help' for more information.\n");
                        return 1;
                    }
                }
            }
            k += 1;
            continue;
        }
        if ac < MAX_ARGS {
            args[ac] = a;
            ac += 1;
        }
        k += 1;
    }
    if let Some(td) = target_dir {
        if ac == 0 {
            puts(out, "mv: missing file operand\nTry 'mv --help' for more information.\n");
            return 1;
        }
        let mut tabs = [0u8; PATH_MAX];
        let tn = shell.abs_path(td, &mut tabs);
        let tap = to_str(&tabs[..tn]);
        match fs::stat(tap) {
            Some(st) if st.mode == fs::MODE_DIR => {}
            Some(_) => {
                puts(out, "mv: target '");
                putb(out, td);
                puts(out, "' is not a directory\n");
                return 1;
            }
            None => {
                puts(out, "mv: failed to access '");
                putb(out, td);
                puts(out, "': No such file or directory\n");
                return 1;
            }
        }
        if ac >= MAX_ARGS {
            puts(out, "mv: too many operands\n");
            return 1;
        }
        args[ac] = td;
        ac += 1;
    }
    if ac < 2 {
        if ac == 0 {
            puts(out, "mv: missing file operand\n");
        } else {
            puts(out, "mv: missing destination file operand after '");
            putb(out, args[0]);
            puts(out, "'\n");
        }
        puts(out, "Try 'mv --help' for more information.\n");
        return 1;
    }
    let dest = args[ac - 1];
    if dest.is_empty() {
        puts(out, "mv: cannot move '");
        putb(out, args[0]);
        puts(out, "' to '': No such file or directory\n");
        return 1;
    }
    let mut dabs = [0u8; PATH_MAX];
    let dn = shell.abs_path(dest, &mut dabs);
    let dap = to_str(&dabs[..dn]);
    let dest_is_dir = fs::stat(dap).map(|s| s.mode == fs::MODE_DIR).unwrap_or(false);
    if ac > 2 && !dest_is_dir {
        puts(out, "mv: target '");
        putb(out, dest);
        puts(out, "' is not a directory\n");
        return 1;
    }
    let mut status = 0;
    for k in 0..ac - 1 {
        let src = args[k];
        if src.is_empty() {
            puts(out, "mv: cannot stat '': No such file or directory\n");
            status = 1;
            continue;
        }
        let mut sabs = [0u8; PATH_MAX];
        let sn = shell.abs_path(src, &mut sabs);
        let sap = to_str(&sabs[..sn]);
        if fs::stat(sap).is_none() {
            puts(out, "mv: cannot stat '");
            putb(out, src);
            puts(out, "': No such file or directory\n");
            status = 1;
            continue;
        }
        let mut tbuf = [0u8; PATH_MAX];
        let mut tdisp = [0u8; PATH_MAX];
        let tn = if dest_is_dir {
            join_path(&dabs[..dn], source_leaf(src), &mut tbuf)
        } else {
            shell.abs_path(dest, &mut tbuf)
        };
        let tdlen = if dest_is_dir {
            join_path(dest, source_leaf(src), &mut tdisp)
        } else {
            let l = dest.len().min(PATH_MAX);
            tdisp[..l].copy_from_slice(&dest[..l]);
            l
        };
        let target = to_str(&tbuf[..tn]);
        if noclobber && fs::stat(target).is_some() && fs::stat(sap).is_some() {
            continue;
        }
        if target == sap {
            puts(out, "mv: '");
            putb(out, src);
            puts(out, "' and '");
            putb(out, &tdisp[..tdlen]);
            puts(out, "' are the same file\n");
            status = 1;
            continue;
        }
        let rc = fs::rename_code(sap, target);
        if rc == 0 {
            if verbose {
                puts(out, "renamed '");
                putb(out, src);
                puts(out, "' -> '");
                putb(out, &tdisp[..tdlen]);
                puts(out, "'\n");
            }
            continue;
        }
        if rc == sys::SVC_EXDEV || rc == sys::SVC_ENOTSUP {
            if !move_by_copy(shell, sap, src, target, out) {
                status = 1;
            } else if verbose {
                puts(out, "renamed '");
                putb(out, src);
                puts(out, "' -> '");
                putb(out, &tdisp[..tdlen]);
                puts(out, "'\n");
            }
            continue;
        }
        puts(out, "mv: cannot move '");
        putb(out, src);
        puts(out, "'\n");
        status = 1;
    }
    status
}

/* WOW32: run a PE32 image straight from a VFS path. Unlike a bare app name
 * this does not go through the built-in table, so any installed .exe works. */
/* NUC programs use SYS_WRITE (serial) only as a fallback: their runtime
 * writes fd 1 into the first writable path below. The parent shell removes
 * stale captures before fork, waits, then replays the captured bytes through
 * the active Sink so `./hello.nuc` behaves like any other terminal command
 * (including pipes and `$(...)`). */
const NUC_CAPTURE_PATHS: [&str; 3] = [
    "/tmp/.novus_nuc_out",
    "/temp/.novus_nuc_out",
    "/.novus_nuc_out",
];

fn nuc_capture_clear() {
    for p in NUC_CAPTURE_PATHS.iter() {
        let _ = fs::unlink(p);
    }
}

fn nuc_capture_drain(out: &mut dyn Sink) {
    for p in NUC_CAPTURE_PATHS.iter() {
        if let Some(fd) = fs::open(p, false) {
            let mut buf = [0u8; 512];
            loop {
                let n = fs::read(fd, &mut buf);
                if n <= 0 { break; }
                out.write(&buf[..n as usize]);
            }
            let _ = fs::close(fd);
            let _ = fs::unlink(p);
        }
    }
}

fn run_nuc_file(shell: &mut Shell, arg: &[u8], out: &mut dyn Sink) -> i32 {
    let mut abs = [0u8; PATH_MAX];
    let n = shell.abs_path(arg, &mut abs);
    let path = to_str(&abs[..n]);
    nuc_capture_clear();
    let pid = sys::fork();
    if pid == 0 {
        let rc = sys::execve(path);
        let _ = rc;
        let _ = sys::write(b"nuc: execve failed\n");
        sys::exit(126);
    }
    if pid < 0 {
        puts(out, "nuc: fork failed\n");
        return 1;
    }
    let status = match sys::wait(pid as u64) {
        Ok(st) => st,
        Err(_) => 1,
    };
    nuc_capture_drain(out);
    status
}

fn cmd_run(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    if cmd.argc < 2 {
        puts(out, "run: missing executable path\n");
        return 1;
    }
    let mut abs = [0u8; PATH_MAX];
    let n = shell.abs_path(cmd.argv[1], &mut abs);
    let path = to_str(&abs[..n]);
    if fs::pe32_exec(path) {
        return 0;
    }
    if fs::stat(path).is_some() {
        return run_nuc_file(shell, cmd.argv[1], out);
    }
    puts(out, "run: cannot start '");
    putb(out, cmd.argv[1]);
    puts(out, "'\n");
    1
}

const WINAPPS: &str = "/Program Files/WinApps";
// One exclusive staging file serialises installs on this volume. Only link
// a complete, closed copy into the visible namespace, never replace a file.
const INSTALL_TEMP: &str = "/Program Files/WinApps/.installing";

fn winapp_path<'a>(leaf: &[u8], buf: &'a mut [u8; PATH_MAX]) -> Option<&'a str> {
    if WINAPPS.len() + 1 + leaf.len() >= PATH_MAX || !(5..=56).contains(&leaf.len())
        || !leaf[leaf.len() - 4..].eq_ignore_ascii_case(b".exe")
        || leaf.iter().any(|b| b.is_ascii_control() || matches!(*b, b'/' | b'\\' | b':'))
    {
        return None;
    }
    let n = join_path(WINAPPS.as_bytes(), leaf, buf);
    core::str::from_utf8(&buf[..n]).ok()
}

// Identify a Windows PE executable envelope without loading or running it.
// Both 32-bit PE32 (i386, runs through WOW32) and 64-bit PE32+ (amd64, runs
// through the Win64 PE loader) are accepted; DLLs are refused. Full section,
// import and relocation validation belongs to the kernel loader.
fn is_pe_executable(fd: u64, dos: &[u8], size: u64) -> bool {
    if dos.len() < 64 || !dos.starts_with(b"MZ") {
        return false;
    }
    let off = u32::from_le_bytes([dos[60], dos[61], dos[62], dos[63]]);
    let mut header = [0u8; 26];
    if off < 64 || fs::pread(fd, &mut header, off as i64) != 26 {
        return false;
    }
    let sections = u16::from_le_bytes([header[6], header[7]]) as u64;
    let optional = u16::from_le_bytes([header[20], header[21]]) as u64;
    let flags = u16::from_le_bytes([header[22], header[23]]);
    let magic = [header[24], header[25]];
    let valid_format = header.starts_with(b"PE\0\0")
        && ((&header[4..6] == b"\x4c\x01" && magic == [0x0b, 0x01] && optional >= 96)
            || (&header[4..6] == b"\x64\x86" && magic == [0x0b, 0x02] && optional >= 112));
    valid_format
        && flags & 0x2002 == 0x0002 // executable, not a DLL
        && sections > 0
        && off as u64 + 24 + optional + 40 * sections <= size
}

fn copy_executable(input: u64, output: u64, expected: u64, out: &mut dyn Sink) -> Result<(), i64> {
    let mut buf = [0u8; fs::IO_MAX];
    let mut copied = 0;
    let mut reported = 0;
    loop {
        let n = fs::read(input, &mut buf);
        if n < 0 { return Err(n); }
        if n == 0 { break; }
        if n as u64 > expected - copied { return Err(sys::SVC_EIO); }
        fs::write_all_result(output, &buf[..n as usize])?;
        copied += n as u64;
        // Report only coarse milestones. The final success message is
        // reserved for a synced file published at its destination.
        let quarter = copied / (expected / 4).max(1);
        if quarter > reported && quarter < 4 {
            puts(out, "install: copied ");
            put_dec(out, copied);
            puts(out, " / ");
            put_dec(out, expected);
            puts(out, " bytes\n");
            reported = quarter;
        }
    }
    if copied != expected { return Err(sys::SVC_EIO); }
    let rc = fs::fsync(output, false);
    if rc != 0 { return Err(rc); }
    Ok(())
}

fn install_executable(input: u64, target: &str, preview: bool, out: &mut dyn Sink) -> Result<u64, i64> {
    let info = fs::fstat(input)?;
    let mut dos = [0u8; 64];
    if info.mode != fs::MODE_FILE || fs::pread(input, &mut dos, 0) != 64 ||
        !is_pe_executable(input, &dos, info.size) {
        puts(out, "install: expected a PE32 (x86) or PE32+ (x64) executable\n");
        return Err(sys::SVC_EINVAL);
    }
    if fs::stat(target).is_some() { return Err(sys::SVC_EEXIST); }
    let parent_exists = match fs::stat(WINAPPS) {
        Some(dir) if dir.mode == fs::MODE_DIR => true,
        Some(_) => return Err(sys::SVC_ENOTDIR),
        None => false,
    };
    if fs::space(if parent_exists { WINAPPS } else { "/Program Files" })
        .is_some_and(|s| s.free < info.size) {
        return Err(sys::SVC_ENOSPC);
    }
    if preview {
        if !parent_exists { puts(out, "would create /Program Files/WinApps\n"); }
        return Ok(info.size);
    }
    if !parent_exists {
        let rc = fs::mkdir_code(WINAPPS);
        if rc != 0 && rc != sys::SVC_EEXIST { return Err(rc); }
    }
    let output = match fs::openat(fs::AT_FDCWD, INSTALL_TEMP, fs::O_WRONLY | fs::O_CREAT | fs::O_EXCL) {
        Err(sys::SVC_EEXIST) => {
            puts(out, "install: WinApps/.installing is busy or left over from an interruption\n");
            return Err(sys::SVC_EBUSY);
        }
        other => other?,
    };
    let result = copy_executable(input, output, info.size, out);
    let closed = fs::close(output);
    let result = result.and_then(|()| {
        if !closed { return Err(sys::SVC_EIO); }
        let rc = fs::link(INSTALL_TEMP, target);
        if rc == 0 { Ok(info.size) } else { Err(rc) }
    });
    if !fs::unlink(INSTALL_TEMP) {
        puts(out, "install: warning: could not clean up WinApps/.installing\n");
    }
    result
}

fn cmd_install(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    if cmd.argc == 2 && cmd.argv[1] == b"--help" {
        help_print_topic(b"install", out);
        return 0;
    }
    let preview = cmd.argc >= 2 && cmd.argv[1] == b"--dry-run";
    if cmd.argc != (if preview { 3 } else { 2 }) {
        help_print_topic(b"install", out);
        return 2;
    }
    let source = cmd.argv[cmd.argc - 1];
    let mut src = [0u8; PATH_MAX];
    let n = shell.abs_path(source, &mut src);
    let mut dest = [0u8; PATH_MAX];
    let leaf = source.rsplit(|&b| b == b'/').next().unwrap_or_default();
    if n >= PATH_MAX - 1 || !src[..n].ends_with(leaf) {
        puts(out, "install: source path too long\n");
        return 2;
    }
    let Some(target) = winapp_path(leaf, &mut dest) else {
        puts(out, "install: invalid .exe file name (maximum 56 bytes)\n");
        return 2;
    };
    let Ok(path) = core::str::from_utf8(&src[..n]) else { return 2 };
    let result = fs::openat(fs::AT_FDCWD, path, fs::O_RDONLY).and_then(|input| {
        let result = install_executable(input, target, preview, out);
        fs::close(input);
        result
    });
    match result {
        Ok(bytes) => {
            puts(out, if preview { "would install " } else { "installed " });
            putb(out, leaf);
            puts(out, " (");
            put_dec(out, bytes);
            puts(out, " bytes) -> ");
            puts(out, target);
            putc(out, b'\n');
            0
        }
        Err(rc) => {
            dir_error(out, "install", source, sys::svc_error_name(rc));
            1
        }
    }
}

fn cmd_uninstall(_shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut dest = [0u8; PATH_MAX];
    if cmd.argc == 2 && cmd.argv[1] == b"--help" {
        help_print_topic(b"uninstall", out);
        return 0;
    }
    if cmd.argc != 2 {
        help_print_topic(b"uninstall", out);
        return 2;
    }
    let Some(target) = winapp_path(cmd.argv[1], &mut dest) else {
        puts(out, "uninstall: give a single .exe file name without a path\n");
        return 2;
    };
    if !fs::stat(target).is_some_and(|s| s.mode == fs::MODE_FILE) {
        dir_error(out, "uninstall", cmd.argv[1], "not a WinApps file");
        return 1;
    }
    let rc = fs::unlink_code(target);
    if rc != 0 {
        dir_error(out, "uninstall", cmd.argv[1], sys::svc_error_name(rc));
        return 1;
    }
    puts(out, "removed ");
    puts(out, target);
    putc(out, b'\n');
    0
}

fn stat_emit_padded(out: &mut dyn Sink, val: &[u8], width: usize, left: bool, zero: bool) {
    let pad = if width > val.len() { width - val.len() } else { 0 };
    if left {
        out.write(val);
        for _ in 0..pad {
            putc(out, b' ');
        }
    } else {
        let pc = if zero { b'0' } else { b' ' };
        for _ in 0..pad {
            putc(out, pc);
        }
        out.write(val);
    }
}

fn stat_emit_quoted(out: &mut dyn Sink, val: &[u8], width: usize, left: bool) {
    let total = val.len() + 2;
    let pad = if width > total { width - total } else { 0 };
    if !left {
        for _ in 0..pad {
            putc(out, b' ');
        }
    }
    putc(out, b'\'');
    out.write(val);
    putc(out, b'\'');
    if left {
        for _ in 0..pad {
            putc(out, b' ');
        }
    }
}

fn stat_emit_format(out: &mut dyn Sink, fmt: &[u8], printf_mode: bool, name: &[u8], st: &fs::Stat) {
    let mut i = 0usize;
    while i < fmt.len() {
        let b = fmt[i];
        if printf_mode && b == b'\\' {
            i += 1;
            if i >= fmt.len() {
                putc(out, b'\\');
                break;
            }
            match fmt[i] {
                b'a' => putc(out, 0x07),
                b'b' => putc(out, 0x08),
                b'e' => putc(out, 0x1b),
                b'f' => putc(out, 0x0c),
                b'n' => putc(out, b'\n'),
                b'r' => putc(out, b'\r'),
                b't' => putc(out, b'\t'),
                b'v' => putc(out, 0x0b),
                b'\\' => putc(out, b'\\'),
                b'"' => putc(out, b'"'),
                b'x' => {
                    let mut v = 0u32;
                    let mut n = 0usize;
                    while i + 1 < fmt.len() && n < 2 {
                        let c = fmt[i + 1];
                        let d = if c.is_ascii_digit() {
                            Some((c - b'0') as u32)
                        } else if (b'a'..=b'f').contains(&c) {
                            Some((c - b'a' + 10) as u32)
                        } else if (b'A'..=b'F').contains(&c) {
                            Some((c - b'A' + 10) as u32)
                        } else {
                            None
                        };
                        match d {
                            Some(x) => {
                                v = v * 16 + x;
                                i += 1;
                                n += 1;
                            }
                            None => break,
                        }
                    }
                    if n == 0 {
                        putc(out, b'x');
                    } else {
                        putc(out, v as u8);
                    }
                }
                c if (b'0'..=b'7').contains(&c) => {
                    let mut v = 0u32;
                    let mut n = 0usize;
                    while n < 3 && i < fmt.len() && (b'0'..=b'7').contains(&fmt[i]) {
                        v = v * 8 + (fmt[i] - b'0') as u32;
                        i += 1;
                        n += 1;
                    }
                    i -= 1;
                    putc(out, v as u8);
                }
                other => {
                    putc(out, b'\\');
                    putc(out, other);
                }
            }
            i += 1;
            continue;
        }
        if b != b'%' {
            putc(out, b);
            i += 1;
            continue;
        }
        i += 1;
        if i >= fmt.len() {
            putc(out, b'%');
            break;
        }
        let mut left = false;
        let mut zero = false;
        let mut width = 0usize;
        loop {
            if i >= fmt.len() {
                break;
            }
            let c = fmt[i];
            if c == b'-' && !left {
                left = true;
                i += 1;
            } else if c == b'0' && width == 0 && !left {
                zero = true;
                i += 1;
            } else if c == b'+' || c == b' ' || c == b'#' {
                i += 1;
            } else {
                break;
            }
        }
        while i < fmt.len() && fmt[i].is_ascii_digit() {
            width = width * 10 + (fmt[i] - b'0') as usize;
            i += 1;
        }
        if i < fmt.len() && fmt[i] == b'.' {
            i += 1;
            while i < fmt.len() && fmt[i].is_ascii_digit() {
                i += 1;
            }
        }
        if i >= fmt.len() {
            putc(out, b'%');
            break;
        }
        let d = fmt[i];
        i += 1;
        match d {
            b'%' => putc(out, b'%'),
            b'n' => stat_emit_padded(out, name, width, left, false),
            b'N' => stat_emit_quoted(out, name, width, left),
            b's' => {
                let mut buf = [0u8; 24];
                let mut len = 0usize;
                let mut v = st.size as u64;
                loop {
                    buf[len] = b'0' + (v % 10) as u8;
                    len += 1;
                    v /= 10;
                    if v == 0 || len == buf.len() {
                        break;
                    }
                }
                let mut rev = [0u8; 24];
                let mut q = 0usize;
                while len > 0 {
                    len -= 1;
                    rev[q] = buf[len];
                    q += 1;
                }
                stat_emit_padded(out, &rev[..q], width, left, zero);
            }
            b'F' => {
                let t: &[u8] = if st.mode == fs::MODE_DIR {
                    b"directory"
                } else if st.size == 0 {
                    b"regular empty file"
                } else {
                    b"regular file"
                };
                stat_emit_padded(out, t, width, left, false);
            }
            /* Directives whose underlying metadata is not tracked by
             * NovusFS (permission bits, owners, links, timestamps, blocks)
             * follow GNU's unknown-directive output: a single '?'. */
            _ => putc(out, b'?'),
        }
    }
}

const STAT_HELP: &[u8] = br#"Usage: stat [OPTION]... FILE...
Display file or file system status.

Mandatory arguments to long options are mandatory for short options too.
  -L, --dereference     follow links
  -f, --file-system     display file system status instead of file status
      --cached=MODE     specify how to use cached attributes;
                          useful on remote file systems. See MODE below
  -c  --format=FORMAT   use the specified FORMAT instead of the default;
                          output a newline after each use of FORMAT
      --printf=FORMAT   like --format, but interpret backslash escapes,
                          and do not output a mandatory trailing newline;
                          if you want a newline, include \n in FORMAT
  -t, --terse           print the information in terse form
      --help     display this help and exit
      --version  output version information and exit

The --cached MODE argument can be; always, never, or default.
`always` will use cached attributes if available, while
`never` will try to synchronize with the latest attributes, and
`default` will leave it up to the underlying file system.

The valid format sequences for files (without --file-system):

  %a   permission bits in octal (note '#' and '0' printf flags)
  %A   permission bits and file type in human readable form
  %b   number of blocks allocated (see %B)
  %B   the size in bytes of each block reported by %b
  %C   SELinux security context string
  %d   device number in decimal
  %D   device number in hex
  %f   raw mode in hex
  %F   file type
  %g   group ID of owner
  %G   group name of owner
  %h   number of hard links
  %i   inode number
  %m   mount point
  %n   file name
  %N   quoted file name with dereference if symbolic link
  %o   optimal I/O transfer size hint
  %s   total size, in bytes
  %t   major device type in hex, for character/block device special files
  %T   minor device type in hex, for character/block device special files
  %u   user ID of owner
  %U   user name of owner
  %w   time of file birth, human-readable; - if unknown
  %W   time of file birth, seconds since Epoch; 0 if unknown
  %x   time of last access, human-readable
  %X   time of last access, seconds since Epoch
  %y   time of last data modification, human-readable
  %Y   time of last data modification, seconds since Epoch
  %z   time of last status change, human-readable
  %Z   time of last status change, seconds since Epoch

Valid format sequences for file systems:

  %a   free blocks available to non-superuser
  %b   total data blocks in file system
  %c   total file nodes in file system
  %d   free file nodes in file system
  %f   free blocks in file system
  %i   file system ID in hex
  %l   maximum length of filenames
  %n   file name
  %s   block size (for faster transfers)
  %S   fundamental block size (for block counts)
  %t   file system type in hex
  %T   file system type in human readable form

--terse is equivalent to the following FORMAT:
    %n %s %b %f %u %g %D %i %h %t %T %X %Y %Z %W %o %C
--terse --file-system is equivalent to the following FORMAT:
    %n %i %l %t %s %S %b %f %a %c %d

NOTE: your shell may have its own version of stat, which usually supersedes
the version described here.  Please refer to your shell's documentation
for details about the options it supports.

GNU coreutils online help: <https://www.gnu.org/software/coreutils/>
Report any translation bugs to <https://translationproject.org/team/>
Full documentation <https://www.gnu.org/software/coreutils/stat>
or available locally via: info '(coreutils) stat invocation'
"#;

const STAT_TERSE_FORMAT: &[u8] =
    b"%n %s %b %f %u %g %D %i %h %t %T %X %Y %Z %W %o %C";

fn cmd_stat(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut fmt: Option<&[u8]> = None;
    let mut printf_mode = false;
    let mut terse = false;
    let mut operands: [&[u8]; MAX_ARGS] = [b""; MAX_ARGS];
    let mut nops = 0usize;
    let mut end_opts = false;
    let mut want_help = false;
    let mut want_version = false;
    let mut k = 1usize;
    while k < cmd.argc {
        let a = cmd.argv[k];
        if end_opts || a.len() < 2 || a[0] != b'-' || a == b"-" {
            if nops < MAX_ARGS {
                operands[nops] = a;
                nops += 1;
            }
            k += 1;
            continue;
        }
        if a == b"--" {
            end_opts = true;
            k += 1;
            continue;
        }
        if a[1] == b'-' {
            let body = &a[2..];
            let eq_at = body.iter().position(|&c| c == b'=');
            let key: &[u8] = match eq_at { Some(q) => &body[..q], None => body };
            let val_part: Option<&[u8]> = match eq_at { Some(q) => Some(&body[q + 1..]), None => None };
            let opts: [&[u8]; 8] = [
                b"dereference", b"file-system", b"format", b"printf",
                b"terse", b"cached", b"help", b"version",
            ];
            let (idx, count) = long_resolve_table(key, &opts);
            if count == 0 {
                puts(out, "stat: unrecognized option '");
                out.write(a);
                puts(out, "'\nTry 'stat --help' for more information.\n");
                return 1;
            }
            if count > 1 {
                long_ambig_msg("stat", a, key, &opts, out);
                return 1;
            }
            let name = opts[idx];
            let no_arg = name == b"dereference" || name == b"file-system"
                || name == b"terse" || name == b"cached"
                || name == b"help" || name == b"version";
            if eq_at.is_some() && no_arg {
                puts(out, "stat: option '--");
                putb(out, name);
                puts(out, "' doesn't allow an argument\nTry 'stat --help' for more information.\n");
                return 1;
            }
            if name == b"format" || name == b"printf" {
                let val: &[u8];
                if let Some(v) = val_part {
                    val = v;
                } else if k + 1 < cmd.argc {
                    k += 1;
                    val = cmd.argv[k];
                } else {
                    puts(out, "stat: option '--");
                    putb(out, name);
                    puts(out, "' requires an argument\nTry 'stat --help' for more information.\n");
                    return 1;
                }
                fmt = Some(val);
                printf_mode = name == b"printf";
            } else if name == b"help" {
                want_help = true;
            } else if name == b"version" {
                want_version = true;
            } else if name == b"terse" {
                terse = true;
            } else if name == b"dereference" || name == b"file-system"
                || name == b"cached" {
                /* accepted compatibility switches; NovusFS exposes a flat mode set */
            }
            k += 1;
            continue;
        }
        let mut j = 1usize;
        while j < a.len() {
            let f = a[j];
            match f {
                b'L' => j += 1,
                b't' => {
                    terse = true;
                    j += 1;
                }
                b'c' => {
                    let val: &[u8] = if j + 1 < a.len() {
                        &a[j + 1..]
                    } else {
                        if k + 1 >= cmd.argc {
                            puts(out, "stat: option requires an argument -- 'c'\nTry 'stat --help' for more information.\n");
                            return 1;
                        }
                        k += 1;
                        cmd.argv[k]
                    };
                    fmt = Some(val);
                    printf_mode = false;
                    j = a.len();
                }
                bad => {
                    puts(out, "stat: invalid option -- '");
                    putc(out, bad);
                    puts(out, "'\nTry 'stat --help' for more information.\n");
                    return 1;
                }
            }
        }
        k += 1;
    }
    if want_help {
        out.write(STAT_HELP);
        return 0;
    }
    if want_version {
        puts(out, "stat (Novus OS nsh) 1.0\n");
        return 0;
    }
    if nops == 0 {
        puts(out, "stat: missing operand\nTry 'stat --help' for more information.\n");
        return 1;
    }
    let mut status = 0;
    for oi in 0..nops {
        let a = operands[oi];
        if a.is_empty() {
            puts(out, "stat: cannot statx '': No such file or directory\n");
            status = 1;
            continue;
        }
        let mut abs = [0u8; PATH_MAX];
        let n = shell.abs_path(a, &mut abs);
        let ap = to_str(&abs[..n]);
        match fs::stat(ap) {
            Some(st) => {
                if let Some(f) = fmt {
                    stat_emit_format(out, f, printf_mode, a, &st);
                    if !printf_mode {
                        putc(out, b'\n');
                    }
                } else if terse {
                    stat_emit_format(out, STAT_TERSE_FORMAT, false, a, &st);
                    putc(out, b'\n');
                } else {
                    puts(out, "  File: ");
                    putb(out, a);
                    putc(out, b'\n');
                    puts(out, "  Size: ");
                    put_dec(out, st.size as u64);
                    putc(out, b'\n');
                    puts(out, "  Type: ");
                    putb(out, if st.mode == fs::MODE_DIR { b"directory" } else { b"regular file" });
                    putc(out, b'\n');
                }
            }
            None => {
                puts(out, "stat: cannot statx '");
                putb(out, a);
                puts(out, "': No such file or directory\n");
                status = 1;
            }
        }
    }
    status
}

const ENV_LINE_MAX: usize = 1024;

fn env_print_vars(shell: &Shell, out: &mut dyn Sink, null: bool) {
    /* `vars` is a fixed VAR_MAX-slot array; only the first `vcount` slots
     * hold variables. Iterating the whole array printed every unused slot as
     * a bare "=" line, so plain `env` (and `export` with no arguments)
     * showed 28 junk lines after the real variables. */
    for v in shell.vars.iter().take(shell.vcount) {
        if v.nlen == 0 || !v.exported {
            continue;
        }
        putb(out, &v.name[..v.nlen]);
        putc(out, b'=');
        putb(out, &v.val[..v.vlen]);
        putc(out, if null { 0 } else { b'\n' });
    }
}

fn env_arg_plain(arg: &[u8]) -> bool {
    !arg.is_empty() && arg.iter().all(|&c| {
        c.is_ascii_alphanumeric()
            || matches!(c, b'_' | b'/' | b'.' | b':' | b'=' | b'+' | b'-' | b',' | b'@' | b'%')
    })
}

/// Append one argument to the reconstructed command line in a form that the
/// nsh tokenizer reads back as exactly the same bytes. Plain path/flag words
/// stay readable; anything else is single-quoted and an embedded quote uses
/// the standard `'\''` splice.
fn env_put_quoted(line: &mut [u8], n: &mut usize, arg: &[u8]) -> bool {
    if env_arg_plain(arg) {
        if *n + arg.len() > line.len() {
            return false;
        }
        line[*n..*n + arg.len()].copy_from_slice(arg);
        *n += arg.len();
        return true;
    }
    let mut need = 2usize;
    for &c in arg {
        need += if c == b'\'' { 4 } else { 1 };
    }
    if *n + need > line.len() {
        return false;
    }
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

fn env_assign_split(a: &[u8]) -> Option<(&[u8], &[u8])> {
    let mut eq = None;
    for (i, &b) in a.iter().enumerate() {
        if b == b'=' {
            eq = Some(i);
            break;
        }
    }
    let p = eq?;
    if p == 0 {
        return None;
    }
    let name = &a[..p];
    if !(name[0] == b'_' || name[0].is_ascii_alphabetic()) {
        return None;
    }
    if !name[1..].iter().all(|&c| c == b'_' || c.is_ascii_alphanumeric()) {
        return None;
    }
    Some((name, &a[p + 1..]))
}

fn env_die_125(out: &mut dyn Sink, msg: &str) -> i32 {
    puts(out, msg);
    puts(out, "\nTry 'env --help' for more information.\n");
    125
}

/// `env [-i] [-u NAME] [-0] [--] [NAME=VALUE ...] [COMMAND [ARG ...]]`:
/// print the environment or run COMMAND against a temporary environment.
/// Before this batch `env` ignored every argument and always printed the
/// shell's variables, so `env FOO=bar cmd`, `env -i`, `env -u PATH` and
/// `env -0` all did the wrong thing.
const ENV_HELP: &str = r#"Usage: env [OPTION]... [-] [NAME=VALUE]... [COMMAND [ARG]...]
Set each NAME to VALUE in the environment and run COMMAND.

Mandatory arguments to long options are mandatory for short options too.
  -i, --ignore-environment  start with an empty environment
  -0, --null           end each output line with NUL, not newline
  -u, --unset=NAME     remove variable from the environment
  -C, --chdir=DIR      change working directory to DIR
  -S, --split-string=S  process and split S into separate arguments;
                        used to pass multiple arguments on shebang lines
      --block-signal[=SIG]    block delivery of SIG signal(s) to COMMAND
      --default-signal[=SIG]  reset handling of SIG signal(s) to the default
      --ignore-signal[=SIG]   set handling of SIG signals(s) to do nothing
      --list-signal-handling  list non default signal handling to stderr
  -v, --debug          print verbose information for each processing step
      --help     display this help and exit
      --version  output version information and exit

A mere - implies -i.  If no COMMAND, print the resulting environment.

SIG may be a signal name like 'PIPE', or a signal number like '13'.
Without SIG, all known signals are included.  Multiple signals can be
comma-separated.

GNU coreutils online help: <https://www.gnu.org/software/coreutils/>
Report any translation bugs to <https://translationproject.org/team/>
Full documentation <https://www.gnu.org/software/coreutils/env>
or available locally via: info '(coreutils) env invocation'
"#;
const ENV_LONGS: [(&[u8], u8); 12] = [
    (b"ignore-environment", 1),
    (b"null", 2),
    (b"unset", 3),
    (b"chdir", 4),
    (b"default-signal", 5),
    (b"ignore-signal", 6),
    (b"block-signal", 7),
    (b"list-signal-handling", 8),
    (b"debug", 9),
    (b"split-string", 10),
    (b"help", 11),
    (b"version", 12),
];

fn env_chdir(shell: &mut Shell, val: &[u8], out: &mut dyn Sink) -> bool {
    let mut abs = [0u8; PATH_MAX];
    let n = shell.abs_path(val, &mut abs);
    if n == 0 {
        puts(out, "env: cannot change directory to '");
        putb(out, val);
        puts(out, "': File name too long\n");
        return false;
    }
    let ap = to_str(&abs[..n]);
    match fs::stat(ap) {
        Some(st) if st.mode == fs::MODE_DIR => {
            shell.cwd[..n].copy_from_slice(&abs[..n]);
            shell.cwd_len = n;
            true
        }
        Some(_) => {
            puts(out, "env: cannot change directory to '");
            putb(out, val);
            puts(out, "': Not a directory\n");
            false
        }
        None => {
            puts(out, "env: cannot change directory to '");
            putb(out, val);
            puts(out, "': No such file or directory\n");
            false
        }
    }
}

fn cmd_env(shell: &mut Shell, cmd: &Cmd, stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut clear = false;
    let mut null = false;
    let mut unsets: [&[u8]; 16] = [&[]; 16];
    let mut unset_n = 0usize;
    let mut assigns: [(&[u8], &[u8]); MAX_ARGS] = [(&[], &[]); MAX_ARGS];
    let mut assign_n = 0usize;
    let mut chdir: Option<&[u8]> = None;
    let mut k = 1usize;
    let mut opts_done = false;
    while k < cmd.argc {
        let a = cmd.argv[k];
        if !opts_done && a == b"--" {
            opts_done = true;
            k += 1;
            continue;
        }
        if !opts_done && a == b"-" {
            clear = true;
            k += 1;
            continue;
        }
        if !opts_done && a.len() > 2 && a[0] == b'-' && a[1] == b'-' {
            let body = &a[2..];
            let eq_at = body.iter().position(|&c| c == b'=');
            let key: &[u8] = match eq_at { Some(q) => &body[..q], None => body };
            let mut exact: Option<u8> = None;
            let mut hit: Option<u8> = None;
            let mut count = 0usize;
            let mut ti = 0usize;
            while ti < ENV_LONGS.len() {
                let (name, id) = ENV_LONGS[ti];
                if name.starts_with(key) {
                    count += 1;
                    if hit.is_none() {
                        hit = Some(id);
                    }
                    if name.len() == key.len() {
                        exact = Some(id);
                    }
                }
                ti += 1;
            }
            if count == 0 {
                puts(out, "env: unrecognized option '");
                putb(out, a);
                puts(out, "'\nTry 'env --help' for more information.\n");
                return 125;
            }
            if count > 1 && exact.is_none() {
                puts(out, "env: option '");
                putb(out, a);
                puts(out, "' is ambiguous; possibilities:");
                let mut qi = 0usize;
                while qi < ENV_LONGS.len() {
                    let (name, _) = ENV_LONGS[qi];
                    if name.starts_with(key) {
                        puts(out, " '--");
                        putb(out, name);
                        puts(out, "'");
                    }
                    qi += 1;
                }
                puts(out, "\nTry 'env --help' for more information.\n");
                return 125;
            }
            let id = exact.or(hit).unwrap();
            let canon: &[u8] = match id {
                1 => b"ignore-environment",
                2 => b"null",
                3 => b"unset",
                4 => b"chdir",
                5 => b"default-signal",
                6 => b"ignore-signal",
                7 => b"block-signal",
                8 => b"list-signal-handling",
                9 => b"debug",
                10 => b"split-string",
                11 => b"help",
                _ => b"version",
            };
            let no_arg = id == 1 || id == 2 || id == 8 || id == 9 || id == 11 || id == 12;
            let need_arg = id == 3 || id == 4 || id == 10;
            if no_arg && eq_at.is_some() {
                puts(out, "env: option '--");
                putb(out, canon);
                puts(out, "' doesn't allow an argument\nTry 'env --help' for more information.\n");
                return 125;
            }
            let mut val: Option<&[u8]> = match eq_at {
                Some(q) => Some(&body[q + 1..]),
                None => None,
            };
            if need_arg {
                if val.is_none() {
                    if k + 1 < cmd.argc {
                        k += 1;
                        val = Some(cmd.argv[k]);
                    } else {
                        puts(out, "env: option '--");
                        putb(out, canon);
                        puts(out, "' requires an argument\nTry 'env --help' for more information.\n");
                        return 125;
                    }
                }
            }
            match id {
                1 => clear = true,
                2 => null = true,
                3 => {
                    if unset_n < unsets.len() {
                        unsets[unset_n] = val.unwrap_or(b"");
                        unset_n += 1;
                    }
                }
                4 => chdir = val,
                5 | 6 | 7 | 8 | 9 => {
                    /* Signal-handling and debug switches are no-ops: nsh has
                     * no signal dispositions or child process debugger. */
                }
                10 => {
                    puts(out, "env: option '--split-string' is not supported in nsh\n");
                    return 125;
                }
                11 => {
                    out.write(ENV_HELP.as_bytes());
                    return 0;
                }
                _ => {
                    puts(out, "env (Novus OS nsh) 1.0\n");
                    return 0;
                }
            }
            k += 1;
            continue;
        }
        if !opts_done && a.len() > 1 && a[0] == b'-' && a != b"-" {
            let mut j = 1usize;
            while j < a.len() {
                let ch = a[j];
                match ch {
                    b'i' => {
                        clear = true;
                        j += 1;
                    }
                    b'0' => {
                        null = true;
                        j += 1;
                    }
                    b'v' => {
                        j += 1;
                    }
                    b'u' | b'C' | b'S' => {
                        let val: &[u8];
                        if j + 1 < a.len() {
                            val = &a[j + 1..];
                        } else if k + 1 < cmd.argc {
                            k += 1;
                            val = cmd.argv[k];
                        } else {
                            puts(out, "env: option requires an argument -- '");
                            putc(out, ch);
                            puts(out, "'\nTry 'env --help' for more information.\n");
                            return 125;
                        }
                        if ch == b'u' {
                            if unset_n < unsets.len() {
                                unsets[unset_n] = val;
                                unset_n += 1;
                            }
                        } else if ch == b'C' {
                            chdir = Some(val);
                        } else {
                            puts(out, "env: option '--split-string' is not supported in nsh\n");
                            return 125;
                        }
                        break;
                    }
                    _ => {
                        puts(out, "env: invalid option -- '");
                        putc(out, ch);
                        puts(out, "'\nTry 'env --help' for more information.\n");
                        return 125;
                    }
                }
            }
            k += 1;
            continue;
        }
        if let Some(pair) = env_assign_split(a) {
            if assign_n < assigns.len() {
                assigns[assign_n] = pair;
                assign_n += 1;
            }
            k += 1;
            continue;
        }
        break;
    }
    let mut saved_cwd = [0u8; PATH_MAX];
    let saved_cwd_len = shell.cwd_len;
    saved_cwd[..saved_cwd_len].copy_from_slice(&shell.cwd[..saved_cwd_len]);
    if let Some(cd) = chdir {
        if !env_chdir(shell, cd, out) {
            return 125;
        }
    }
    let saved_vars = shell.vars;
    let saved_vcount = shell.vcount;
    if clear {
        shell.vcount = 0;
    }
    for i in 0..unset_n {
        shell.del_var(unsets[i]);
    }
    for i in 0..assign_n {
        shell.set_var(assigns[i].0, assigns[i].1);
        shell.set_var_exported(assigns[i].0, true);
    }
    if k >= cmd.argc {
        env_print_vars(shell, out, null);
        shell.vars = saved_vars;
        shell.vcount = saved_vcount;
        shell.cwd[..saved_cwd_len].copy_from_slice(&saved_cwd[..saved_cwd_len]);
        shell.cwd_len = saved_cwd_len;
        return 0;
    }
    let mut line = [0u8; ENV_LINE_MAX];
    let mut n = 0usize;
    let mut ok = true;
    for i in k..cmd.argc {
        if i > k {
            if n >= ENV_LINE_MAX {
                ok = false;
                break;
            }
            line[n] = b' ';
            n += 1;
        }
        if !env_put_quoted(&mut line, &mut n, cmd.argv[i]) {
            ok = false;
            break;
        }
    }
    let rc = if !ok {
        puts(out, "env: command too long\n");
        2
    } else {
        let r = shell.run_env_command(&line[..n], out, stdin);
        if r < 0 { puts(out, "env: nesting too deep\n"); 1 } else { r }
    };
    shell.vars = saved_vars;
    shell.vcount = saved_vcount;
    shell.cwd[..saved_cwd_len].copy_from_slice(&saved_cwd[..saved_cwd_len]);
    shell.cwd_len = saved_cwd_len;
    rc
}

const EXPORT_USAGE: &[u8] = b"export: usage: export [-fn] [name[=value] ...] or export -p\n";

fn export_put_quoted(out: &mut dyn Sink, val: &[u8]) {
    for &c in val {
        match c {
            b'\\' | b'"' | b'$' | b'`' => {
                putc(out, b'\\');
                putc(out, c);
            }
            b'\n' => putc(out, b'\n'),
            _ => putc(out, c),
        }
    }
}

fn export_print(shell: &Shell, out: &mut dyn Sink) {
    let mut i = 0usize;
    while i < shell.var_count() {
        if let Some((name, val)) = shell.var_at(i) {
            if shell.is_var_exported(name) {
                puts(out, "declare -x ");
                putb(out, name);
                puts(out, "=\"");
                export_put_quoted(out, val);
                puts(out, "\"\n");
            }
        }
        i += 1;
    }
}

fn cmd_export(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut print_mode = false;
    let mut unexport = false;
    let mut funcs = false;
    let mut k = 1usize;
    while k < cmd.argc {
        let a = cmd.argv[k];
        if a == b"--" {
            k += 1;
            break;
        }
        if a.len() > 1 && a[0] == b'-' && a != b"-" {
            if a.len() > 2 && a[1] == b'-' {
                puts(out, "export: --: invalid option\n");
                out.write(EXPORT_USAGE);
                return 2;
            }
            for &f in &a[1..] {
                match f {
                    b'p' => print_mode = true,
                    b'n' => unexport = true,
                    b'f' => funcs = true,
                    _ => {
                        puts(out, "export: -");
                        putc(out, f);
                        puts(out, ": invalid option\n");
                        out.write(EXPORT_USAGE);
                        return 2;
                    }
                }
            }
            k += 1;
            continue;
        }
        break;
    }
    if print_mode {
        if k >= cmd.argc {
            export_print(shell, out);
            return 0;
        }
        /* `export -p name...` does not dump every exported variable: with
         * operands it validates the identifiers and prints nothing, matching
         * bash, instead of ignoring the operands and listing the environment. */
        let mut status = 0;
        while k < cmd.argc {
            let a = cmd.argv[k];
            k += 1;
            let name = match a.iter().position(|&b| b == b'=') {
                Some(p) => &a[..p],
                None => a,
            };
            if !read_is_ident(name) {
                puts(out, "export: ");
                putb(out, name);
                puts(out, ": not a valid identifier\n");
                status = 1;
            }
        }
        return status;
    }
    if k >= cmd.argc {
        if k > 1 || unexport || funcs {
            return 0;
        }
        return cmd_env(shell, cmd, _stdin, out);
    }
    let mut status = 0;
    while k < cmd.argc {
        let a = cmd.argv[k];
        k += 1;
        let mut eq = None;
        for (i, &b) in a.iter().enumerate() {
            if b == b'=' {
                eq = Some(i);
                break;
            }
        }
        let name = match eq {
            Some(p) => &a[..p],
            None => a,
        };
        if !read_is_ident(name) {
            puts(out, "export: ");
            putb(out, name);
            puts(out, ": not a valid identifier\n");
            status = 1;
            continue;
        }
        if funcs {
            puts(out, "export: ");
            putb(out, name);
            puts(out, ": not a function\n");
            status = 1;
            continue;
        }
        match eq {
            Some(p) => {
                if shell.is_var_readonly(name) {
                    puts(out, "export: ");
                    putb(out, name);
                    puts(out, ": readonly variable\n");
                    status = 1;
                    continue;
                }
                shell.set_var(name, &a[p + 1..]);
                shell.set_var_exported(name, !unexport);
            }
            None => {
                if unexport {
                    shell.set_var_exported(name, false);
                } else if shell.get_var(name).is_some() {
                    shell.set_var_exported(name, true);
                }
            }
        }
    }
    status
}

fn cmd_unset(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut unset_vars = false;
    let mut unset_funcs = false;
    let mut unset_refs = false;
    let mut saw_opt = false;
    let mut k = 1usize;
    while k < cmd.argc {
        let a = cmd.argv[k];
        if a == b"--" {
            k += 1;
            break;
        }
        if a.len() > 1 && a[0] == b'-' && a != b"-" {
            if a.len() > 2 && a[1] == b'-' {
                puts(out, "unset: --: invalid option\n");
                puts(out, "unset: usage: unset [-f] [-v] [-n] [name ...]\n");
                return 2;
            }
            for &f in &a[1..] {
                match f {
                    b'v' => {
                        unset_vars = true;
                        saw_opt = true;
                    }
                    b'f' => {
                        unset_funcs = true;
                        saw_opt = true;
                    }
                    b'n' => {
                        unset_refs = true;
                        saw_opt = true;
                    }
                    _ => {
                        puts(out, "unset: -");
                        putc(out, f);
                        puts(out, ": invalid option\n");
                        puts(out, "unset: usage: unset [-f] [-v] [-n] [name ...]\n");
                        return 2;
                    }
                }
            }
            k += 1;
            continue;
        }
        break;
    }
    if unset_funcs && unset_vars {
        puts(out, "unset: cannot simultaneously unset a function and a variable\n");
        return 1;
    }
    /* -n selects name references (unsupported here, so a plain variable is
     * left untouched); combining it with -v must not delete the variable. */
    let mut status = 0;
    if !saw_opt || (unset_vars && !unset_refs) {
        while k < cmd.argc {
            let name = cmd.argv[k];
            if shell.is_var_readonly(name) {
                puts(out, "unset: ");
                putb(out, name);
                puts(out, ": cannot unset: readonly variable\n");
                status = 1;
            } else {
                shell.del_var(name);
            }
            k += 1;
        }
    }
    status
}

const READONLY_USAGE: &[u8] = b"Usage: readonly [-p] [NAME[=VALUE]]...\nMark shell variables as read-only.\n  -p  display a list of all read-only variables\n  --  end of options\n";

fn cmd_readonly(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut print_mode = false;
    let mut k = 1usize;
    let mut opts_done = false;
    while k < cmd.argc {
        let a = cmd.argv[k];
        if !opts_done && a == b"--" {
            opts_done = true;
            k += 1;
            continue;
        }
        if !opts_done && a.len() > 1 && a[0] == b'-' && a != b"-" {
            if a == b"--help" {
                out.write(READONLY_USAGE);
                return 0;
            }
            if a == b"--version" {
                puts(out, "readonly (Novus OS nsh) 1.0\n");
                return 0;
            }
            for &f in &a[1..] {
                match f {
                    b'p' => print_mode = true,
                    _ => {
                        puts(out, "readonly: -");
                        putc(out, f);
                        puts(out, ": invalid option\n");
                        out.write(READONLY_USAGE);
                        return 2;
                    }
                }
            }
            k += 1;
            continue;
        }
        break;
    }
    if print_mode {
        if k >= cmd.argc {
            for i in 0..shell.var_count() {
                if let Some((name, val)) = shell.var_at(i) {
                    if shell.is_var_readonly(name) {
                        puts(out, "declare -r ");
                        putb(out, name);
                        puts(out, "=\"");
                        export_put_quoted(out, val);
                        puts(out, "\"\n");
                    }
                }
            }
            return 0;
        }
        let mut status = 0;
        while k < cmd.argc {
            let a = cmd.argv[k];
            k += 1;
            let name = match a.iter().position(|&b| b == b'=') {
                Some(p) => &a[..p],
                None => a,
            };
            if !read_is_ident(name) {
                puts(out, "readonly: ");
                putb(out, name);
                puts(out, ": not a valid identifier\n");
                status = 1;
            }
        }
        return status;
    }
    let mut status = 0;
    while k < cmd.argc {
        let a = cmd.argv[k];
        k += 1;
        let eq = a.iter().position(|&b| b == b'=');
        let name = match eq { Some(p) => &a[..p], None => a };
        if !read_is_ident(name) {
            puts(out, "readonly: ");
            putb(out, name);
            puts(out, ": not a valid identifier\n");
            status = 1;
            continue;
        }
        match eq {
            Some(p) => {
                if shell.is_var_readonly(name) {
                    puts(out, "readonly: ");
                    putb(out, name);
                    puts(out, ": readonly variable\n");
                    status = 1;
                } else {
                    shell.set_var(name, &a[p + 1..]);
                    shell.mark_var_readonly(name);
                }
            }
            None => shell.mark_var_readonly(name),
        }
    }
    status
}

fn cmd_clear(_shell: &mut Shell, _cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    out.clear_screen();
    0
}

fn cmd_ps(_shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    use core::fmt::{self, Write};

    struct Output<'a>(&'a mut dyn Sink);
    impl Write for Output<'_> {
        fn write_str(&mut self, s: &str) -> fmt::Result {
            self.0.write(s.as_bytes());
            Ok(())
        }
    }
    const PS_USAGE: &[u8] = b"Usage: ps [OPTION]...\nReport a snapshot of current processes.\n  -e, -A  show all processes\n  -f      full-format listing\n  -p PID  select processes by PID\n";

    let mut full = false;
    let mut filter = [0u64; MAX_ARGS];
    let mut nfilter = 0usize;
    let mut i = 1usize;
    let mut opt_error = false;
    while i < cmd.argc {
        let a = cmd.argv[i];
        if a == b"--help" {
            out.write(PS_USAGE);
            return 0;
        }
        if a == b"--" {
            i += 1;
            if i < cmd.argc { opt_error = true; }
            break;
        }
        if a.len() > 1 && a[0] == b'-' {
            if a.starts_with(b"--") {
                puts(out, "ps: unrecognized option '");
                putb(out, a);
                puts(out, "'\n");
                opt_error = true;
                break;
            }
            let mut ci = 1usize;
            while ci < a.len() {
                match a[ci] {
                    b'e' | b'A' => ci += 1,
                    b'f' => { full = true; ci += 1; }
                    b'p' => {
                        let val: &[u8];
                        if ci + 1 < a.len() {
                            val = &a[ci + 1..];
                        } else {
                            i += 1;
                            if i >= cmd.argc {
                                puts(out, "ps: option requires an argument -- 'p'\n");
                                opt_error = true;
                                break;
                            }
                            val = cmd.argv[i];
                        }
                        let mut start = 0usize;
                        for k in 0..=val.len() {
                            if k == val.len() || val[k] == b',' {
                                if k == start {
                                    puts(out, "ps: invalid process id: '");
                                    putb(out, val);
                                    puts(out, "'\n");
                                    opt_error = true;
                                    break;
                                }
                                let mut pid = 0u64;
                                let mut ok = true;
                                for &b in &val[start..k] {
                                    if !b.is_ascii_digit() { ok = false; break; }
                                    pid = pid.saturating_mul(10).saturating_add((b - b'0') as u64);
                                }
                                if !ok {
                                    puts(out, "ps: invalid process id: '");
                                    putb(out, val);
                                    puts(out, "'\n");
                                    opt_error = true;
                                    break;
                                }
                                if nfilter < filter.len() {
                                    filter[nfilter] = pid;
                                    nfilter += 1;
                                }
                                start = k + 1;
                            }
                        }
                        if opt_error { break; }
                        ci = a.len();
                    }
                    _ => {
                        puts(out, "ps: invalid option -- '");
                        putc(out, a[ci]);
                        puts(out, "'\n");
                        opt_error = true;
                        break;
                    }
                }
            }
            if opt_error { break; }
        } else {
            puts(out, "ps: extra operand '");
            putb(out, a);
            puts(out, "'\n");
            opt_error = true;
            break;
        }
        i += 1;
    }
    if opt_error {
        out.write(PS_USAGE);
        return 2;
    }

    let mut records = [sys::ProcessInfo::default(); sys::PROCESS_MAX];
    let count = sys::process_list(&mut records);
    if count < 0 {
        puts(out, "ps: cannot query tasks\n");
        return 1;
    }
    let mut out = Output(out);
    if full {
        let _ = writeln!(out, "USER       PID {:>8} {:<9} NAME", "PPID", "STATE");
    } else {
        let _ = writeln!(out, "{:>20} {:>20} {:<9} NAME", "PID", "PPID", "STATE");
    }
    let mut matched = 0usize;
    for record in &records[..count as usize] {
        if nfilter > 0 && !filter[..nfilter].contains(&record.pid) {
            continue;
        }
        matched += 1;
        let name_len = record.name.iter().position(|&b| b == 0).unwrap_or(record.name.len());
        let state = match record.state {
            1 => "READY",
            2 => "RUNNING",
            3 => "EXITED",
            4 => "BLOCKED",
            5 => "SUSPENDED",
            _ => "?",
        };
        if full {
            let _ = writeln!(out, "{:<9} {:>5} {:>8} {:<9} {}",
                             "user", record.pid, record.ppid, state, to_str(&record.name[..name_len]));
        } else {
            let _ = writeln!(out, "{:>20} {:>20} {:<9} {}", record.pid, record.ppid,
                             state, to_str(&record.name[..name_len]));
        }
    }
    if nfilter > 0 && matched == 0 { 1 } else { 0 }
}

/// "UTC+08:00" / "UTC-03:00", from the rules in apps/src/tzfmt.rs so the host
/// test drives the same code. The old two-entry label answered "UTC" for every
/// offset but +8: `date` under a +5 kernel zone printed a shifted time beside a
/// "UTC" that denied the shift, and a west-of-UTC zone could not be named.
fn put_tz(out: &mut dyn Sink, hours: i64) {
    let mut buf = [0u8; 9];

    if let Some(n) = crate::tzfmt::format_hours(hours, &mut buf) {
        out.write(&buf[..n]);
    }
}

/// The zone beside a clock reading, or an honest "unknown" when the kernel
/// refused the read. `sys::tz_hours` answers `None` for a refusal instead of
/// letting the errno (-6 = SVC_EPERM) be formatted as a zone, which is how a
/// +8 machine could print "UTC-06:00".
fn put_clock_zone(out: &mut dyn Sink) {
    match crate::sys::tz_hours() {
        Some(hours) => put_tz(out, hours),
        None => puts(out, "zone unavailable"),
    }
}

fn cmd_tz(_shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    if cmd.argc == 3 && cmd.argv[1] == b"set" {
        let Some(hours) = crate::tzfmt::parse_hours(cmd.argv[2]) else {
            puts(out, "tz: expected a whole-hour offset from -14 to +14, for example UTC+8 or -3\n");
            return 1;
        };
        if !crate::sys::tz_set(hours) {
            puts(out, "tz: the kernel rejected that offset\n");
            return 1;
        }
    } else if cmd.argc != 1 && !(cmd.argc == 2 && cmd.argv[1] == b"show") {
        puts(out, "usage: tz [show | set <UTC+N | UTC-N | N | -N>]\n");
        return 1;
    }
    put_clock_zone(out);
    putc(out, b'\n');
    0
}

#[derive(Clone, Copy)]
struct DateValue {
    year: i64,
    month: u32,
    day: u32,
    hour: u32,
    minute: u32,
    second: u32,
    weekday: u32, /* Sunday = 0 */
    yday0: u32,
    epoch: i64,
}

fn date_is_leap(y: i64) -> bool {
    (y % 4 == 0 && y % 100 != 0) || y % 400 == 0
}

fn date_month_days(y: i64, m: u32) -> u32 {
    match m {
        1 | 3 | 5 | 7 | 8 | 10 | 12 => 31,
        4 | 6 | 9 | 11 => 30,
        2 => if date_is_leap(y) { 29 } else { 28 },
        _ => 0,
    }
}

/* Days since 1970-01-01 for a proleptic Gregorian date (Howard Hinnant's
 * civil calendar algorithm). Avoids libc timegm/mktime in the freestanding
 * shell and handles negative epochs (before 1970) with floor division. */
fn date_days_from_civil(y: i64, m: u32, d: u32) -> i64 {
    let y = if m <= 2 { y - 1 } else { y };
    let era = if y >= 0 { y } else { y - 399 } / 400;
    let yoe = y - era * 400;
    let mp = ((m + 9) % 12) as i64;
    let doy = (153 * mp + 2) / 5 + d as i64 - 1;
    let doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    era * 146097 + doe - 719468
}

fn date_civil_from_days(z: i64) -> (i64, u32, u32) {
    let z = z + 719468;
    let era = if z >= 0 { z } else { z - 146096 } / 146097;
    let doe = z - era * 146097;
    let yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    let y = yoe + era * 400;
    let doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    let mp = (5 * doy + 2) / 153;
    let d = (doy - (153 * mp + 2) / 5 + 1) as u32;
    let m = if mp < 10 { mp + 3 } else { mp - 9 } as u32;
    (if m <= 2 { y + 1 } else { y }, m, d)
}

fn date_from_epoch(epoch: i64, offset_secs: i64) -> DateValue {
    let local = epoch + offset_secs;
    let days = local.div_euclid(86400);
    let rem = local.rem_euclid(86400) as u32;
    let (y, m, d) = date_civil_from_days(days);
    let weekday = (days + 4).rem_euclid(7) as u32;
    let yday0 = (days - date_days_from_civil(y, 1, 1)) as u32;
    DateValue {
        year: y, month: m, day: d,
        hour: rem / 3600, minute: (rem % 3600) / 60, second: rem % 60,
        weekday, yday0, epoch,
    }
}

fn date_parse_i64(s: &[u8]) -> Option<i64> {
    if s.is_empty() { return None; }
    let mut i = 0usize;
    let mut neg = false;
    if s[0] == b'+' || s[0] == b'-' {
        neg = s[0] == b'-';
        i = 1;
    }
    if i >= s.len() { return None; }
    let mut v: i64 = 0;
    while i < s.len() {
        let c = s[i];
        if !c.is_ascii_digit() { return None; }
        v = v.checked_mul(10)?.checked_add((c - b'0') as i64)?;
        i += 1;
    }
    Some(if neg { -v } else { v })
}

fn date_parse_uint(s: &[u8]) -> Option<u32> {
    if s.is_empty() || s.len() > 6 { return None; }
    let mut v = 0u32;
    for &c in s {
        if !c.is_ascii_digit() { return None; }
        v = v * 10 + (c - b'0') as u32;
    }
    Some(v)
}

/// Parse the small GNU date input subset the shell can honour without a
/// timezone database or relative-date parser: `@EPOCH`, `now`, `today`,
/// `yesterday`, `tomorrow`, `next day`, `last day`, `YYYY-MM-DD` with an
/// optional `[ T]HH:MM:SS`. ISO input is local wall time (UTC under -u).
fn date_parse_arg(s: &[u8], utc: bool, offset_secs: i64, now_epoch: i64) -> Option<i64> {
    if s == b"now" || s == b"today" { return Some(now_epoch); }
    if s == b"yesterday" || s == b"last day" { return Some(now_epoch - 86400); }
    if s == b"tomorrow" || s == b"next day" { return Some(now_epoch + 86400); }
    if !s.is_empty() && s[0] == b'@' {
        return date_parse_i64(&s[1..]);
    }
    /* Date part: one or more digits, '-', digits, '-', digits. */
    let mut i = 0usize;
    while i < s.len() && s[i].is_ascii_digit() { i += 1; }
    if i == 0 || i >= s.len() || s[i] != b'-' { return None; }
    let y = date_parse_i64(&s[..i])?;
    i += 1;
    let ms = i;
    while i < s.len() && s[i].is_ascii_digit() { i += 1; }
    if i == ms || i >= s.len() || s[i] != b'-' { return None; }
    let m = date_parse_uint(&s[ms..i])?;
    i += 1;
    let ds = i;
    while i < s.len() && s[i].is_ascii_digit() { i += 1; }
    if i == ds { return None; }
    let d = date_parse_uint(&s[ds..i])?;
    if !(1..=12).contains(&m) || d == 0 || d > date_month_days(y, m) { return None; }
    let mut h = 0u32;
    let mut mi = 0u32;
    let mut se = 0u32;
    if i < s.len() {
        if s[i] != b' ' && s[i] != b'T' { return None; }
        i += 1;
        let hs = i;
        while i < s.len() && s[i].is_ascii_digit() { i += 1; }
        if i == hs || i >= s.len() || s[i] != b':' { return None; }
        h = date_parse_uint(&s[hs..i])?;
        i += 1;
        let mis = i;
        while i < s.len() && s[i].is_ascii_digit() { i += 1; }
        if i == mis || i >= s.len() || s[i] != b':' { return None; }
        mi = date_parse_uint(&s[mis..i])?;
        i += 1;
        se = date_parse_uint(&s[i..])?;
        if h > 23 || mi > 59 || se > 59 { return None; }
    }
    let local = date_days_from_civil(y, m, d) * 86400
        + (h * 3600 + mi * 60 + se) as i64;
    Some(if utc { local } else { local - offset_secs })
}

const DATE_MON_ABBR: [&[u8]; 12] = [b"Jan", b"Feb", b"Mar", b"Apr", b"May", b"Jun",
    b"Jul", b"Aug", b"Sep", b"Oct", b"Nov", b"Dec"];
const DATE_MON_FULL: [&[u8]; 12] = [b"January", b"February", b"March", b"April", b"May", b"June",
    b"July", b"August", b"September", b"October", b"November", b"December"];
const DATE_DAY_ABBR: [&[u8]; 7] = [b"Sun", b"Mon", b"Tue", b"Wed", b"Thu", b"Fri", b"Sat"];
const DATE_DAY_FULL: [&[u8]; 7] = [b"Sunday", b"Monday", b"Tuesday", b"Wednesday", b"Thursday", b"Friday", b"Saturday"];

fn date_put_num(out: &mut dyn Sink, v: u64, width: usize, pad: u8) {
    let mut buf = [0u8; 24];
    let mut n = 0usize;
    let mut x = v;
    loop {
        buf[n] = b'0' + (x % 10) as u8;
        n += 1;
        x /= 10;
        if x == 0 { break; }
    }
    let digits = n;
    while n < width {
        putc(out, pad);
        n += 1;
    }
    let mut j = digits;
    while j > 0 {
        j -= 1;
        putc(out, buf[j]);
    }
}

/// Format one date with strftime-style directives. `pad` defaults to `0`;
/// `-` removes padding, `_` pads with spaces. The composite directives expand
/// to a fixed C-locale string and recurse once.
fn date_format(out: &mut dyn Sink, fmt: &[u8], dt: &DateValue, off: i64, zone: &[u8]) {
    let mut i = 0usize;
    while i < fmt.len() {
        if fmt[i] != b'%' {
            putc(out, fmt[i]);
            i += 1;
            continue;
        }
        i += 1;
        if i >= fmt.len() {
            putc(out, b'%');
            break;
        }
        let mut pad = b'0';
        let mut nopad = false;
        let mut colon = false;
        if fmt[i] == b'-' { nopad = true; i += 1; }
        else if fmt[i] == b'_' { pad = b' '; i += 1; }
        else if fmt[i] == b'0' { i += 1; }
        if i < fmt.len() && fmt[i] == b':' { colon = true; i += 1; }
        if i >= fmt.len() { break; }
        let spec = fmt[i];
        i += 1;
        let mut pw = 2usize;
        if nopad { pw = 1; }
        match spec {
            b'%' => putc(out, b'%'),
            b'n' => putc(out, b'\n'),
            b't' => putc(out, b'\t'),
            b'a' => out.write(DATE_DAY_ABBR[dt.weekday as usize]),
            b'A' => out.write(DATE_DAY_FULL[dt.weekday as usize]),
            b'b' | b'h' => out.write(DATE_MON_ABBR[(dt.month - 1) as usize]),
            b'B' => out.write(DATE_MON_FULL[(dt.month - 1) as usize]),
            b'c' => date_format(out, b"%a %b %e %H:%M:%S %Y", dt, off, zone),
            b'C' => date_put_num(out, (dt.year / 100) as u64, pw, pad),
            b'd' => date_put_num(out, dt.day as u64, pw, pad),
            b'D' | b'x' => date_format(out, b"%m/%d/%y", dt, off, zone),
            b'e' => date_put_num(out, dt.day as u64, if nopad { 1 } else { 2 }, if nopad { b' ' } else { b' ' }),
            b'F' => date_format(out, b"%Y-%m-%d", dt, off, zone),
            b'g' => {
                let wd_mon = ((dt.weekday + 6) % 7) as i64;
                let th = date_days_from_civil(dt.year, dt.month, dt.day) - wd_mon + 3;
                let (iy, _, _) = date_civil_from_days(th);
                date_put_num(out, iy.rem_euclid(100) as u64, pw, pad);
            }
            b'G' => {
                let wd_mon = ((dt.weekday + 6) % 7) as i64;
                let th = date_days_from_civil(dt.year, dt.month, dt.day) - wd_mon + 3;
                let (iy, _, _) = date_civil_from_days(th);
                date_put_num(out, iy as u64, if nopad { 1 } else { 4 }, pad);
            }
            b'H' => date_put_num(out, dt.hour as u64, pw, pad),
            b'I' => {
                let h = dt.hour % 12;
                date_put_num(out, if h == 0 { 12 } else { h } as u64, pw, pad);
            }
            b'j' => date_put_num(out, dt.yday0 as u64 + 1, if nopad { 1 } else { 3 }, pad),
            b'k' => date_put_num(out, dt.hour as u64, if nopad { 1 } else { 2 }, b' '),
            b'l' => {
                let h = dt.hour % 12;
                date_put_num(out, if h == 0 { 12 } else { h } as u64, if nopad { 1 } else { 2 }, b' ');
            }
            b'm' => date_put_num(out, dt.month as u64, pw, pad),
            b'M' => date_put_num(out, dt.minute as u64, pw, pad),
            b'N' => out.write(b"000000000"),
            b'p' => out.write(if dt.hour < 12 { b"AM" } else { b"PM" }),
            b'P' => out.write(if dt.hour < 12 { b"am" } else { b"pm" }),
            b'q' => date_put_num(out, ((dt.month - 1) / 3 + 1) as u64, 1, b'0'),
            b'r' => date_format(out, b"%I:%M:%S %p", dt, off, zone),
            b'R' => date_format(out, b"%H:%M", dt, off, zone),
            b's' => {
                if dt.epoch < 0 {
                    putc(out, b'-');
                    put_dec(out, dt.epoch.unsigned_abs() as u64);
                } else {
                    put_dec(out, dt.epoch as u64);
                }
            }
            b'S' => date_put_num(out, dt.second as u64, pw, pad),
            b'T' | b'X' => date_format(out, b"%H:%M:%S", dt, off, zone),
            b'u' => date_put_num(out, if dt.weekday == 0 { 7 } else { dt.weekday } as u64, 1, b'0'),
            b'U' => {
                let w = (dt.yday0 as i64 + 7 - dt.weekday as i64) / 7;
                date_put_num(out, w as u64, pw, pad);
            }
            b'V' => {
                let wd_mon = ((dt.weekday + 6) % 7) as i64;
                let th = date_days_from_civil(dt.year, dt.month, dt.day) - wd_mon + 3;
                let (iy, _, _) = date_civil_from_days(th);
                let w = (th - date_days_from_civil(iy, 1, 1)) / 7 + 1;
                date_put_num(out, w as u64, pw, pad);
            }
            b'w' => date_put_num(out, dt.weekday as u64, 1, b'0'),
            b'W' => {
                let wd_mon = ((dt.weekday + 6) % 7) as i64;
                let w = (dt.yday0 as i64 + 7 - wd_mon) / 7;
                date_put_num(out, w as u64, pw, pad);
            }
            b'y' => date_put_num(out, dt.year.rem_euclid(100) as u64, pw, pad),
            b'Y' => date_put_num(out, dt.year.max(0) as u64, if nopad { 1 } else { 4 }, pad),
            b'z' | b'Z' => {
                if spec == b'Z' {
                    out.write(zone);
                } else {
                    putc(out, if off >= 0 { b'+' } else { b'-' });
                    let a = off.abs();
                    date_put_num(out, (a / 3600) as u64, 2, b'0');
                    if colon { putc(out, b':'); }
                    date_put_num(out, ((a % 3600) / 60) as u64, 2, b'0');
                }
            }
            _ => {
                putc(out, b'%');
                putc(out, spec);
            }
        }
    }
}

fn date_iso_format(name: &[u8]) -> Option<&'static [u8]> {
    match name {
        b"" | b"date" => Some(b"%F"),
        b"hours" => Some(b"%FT%H%:z"),
        b"minutes" => Some(b"%FT%H:%M%:z"),
        b"seconds" => Some(b"%FT%T%:z"),
        b"ns" => Some(b"%FT%T,%N%:z"),
        _ => None,
    }
}

const DATE_HELP: &[u8] = br#"Usage: date [OPTION]... [+FORMAT]
  or:  date [-u|--utc|--universal] [MMDDhhmm[[CC]YY][.ss]]
Display the current time in the given FORMAT, or set the system date.

Mandatory arguments to long options are mandatory for short options too.
  -d, --date=STRING          display time described by STRING, not 'now'
      --debug                annotate the parsed date,
                              and warn about questionable usage to stderr
  -f, --file=DATEFILE        like --date; once for each line of DATEFILE
  -I[FMT], --iso-8601[=FMT]  output date/time in ISO 8601 format.
                               FMT='date' for date only (the default),
                               'hours', 'minutes', 'seconds', or 'ns'
                               for date and time to the indicated precision.
                               Example: 2006-08-14T02:34:56-06:00
  -R, --rfc-email            output date and time in RFC 5322 format.
                               Example: Mon, 14 Aug 2006 02:34:56 -0600
      --rfc-3339=FMT         output date/time in RFC 3339 format.
                               FMT='date', 'seconds', or 'ns'
                               for date and time to the indicated precision.
                               Example: 2006-08-14 02:34:56-06:00
  -r, --reference=FILE       display the last modification time of FILE
  -s, --set=STRING           set time described by STRING
  -u, --utc, --universal     print or set Coordinated Universal Time (UTC)
      --help     display this help and exit
      --version  output version information and exit

FORMAT controls the output.  Interpreted sequences are:

  %%   a literal %
  %a   locale's abbreviated weekday name (e.g., Sun)
  %A   locale's full weekday name (e.g., Sunday)
  %b   locale's abbreviated month name (e.g., Jan)
  %B   locale's full month name (e.g., January)
  %c   locale's date and time (e.g., Thu Mar  3 23:05:25 2005)
  %C   century; like %Y, except omit last two digits (e.g., 20)
  %d   day of month (e.g., 01)
  %D   date; same as %m/%d/%y
  %e   day of month, space padded; same as %_d
  %F   full date; like %+4Y-%m-%d
  %g   last two digits of year of ISO week number (see %G)
  %G   year of ISO week number (see %V); normally useful only with %V
  %h   same as %b
  %H   hour (00..23)
  %I   hour (01..12)
  %j   day of year (001..366)
  %k   hour, space padded ( 0..23); same as %_H
  %l   hour, space padded ( 1..12); same as %_I
  %m   month (01..12)
  %M   minute (00..59)
  %n   a newline
  %N   nanoseconds (000000000..999999999)
  %p   locale's equivalent of either AM or PM; blank if not known
  %P   like %p, but lower case
  %q   quarter of year (1..4)
  %r   locale's 12-hour clock time (e.g., 11:11:04 PM)
  %R   24-hour hour and minute; same as %H:%M
  %s   seconds since 1970-01-01 00:00:00 UTC
  %S   second (00..60)
  %t   a tab
  %T   time; same as %H:%M:%S
  %u   day of week (1..7); 1 is Monday
  %U   week number of year, with Sunday as first day of week (00..53)
  %V   ISO week number, with Monday as first day of week (01..53)
  %w   day of week (0..6); 0 is Sunday
  %W   week number of year, with Monday as first day of week (00..53)
  %x   locale's date representation (e.g., 12/31/99)
  %X   locale's time representation (e.g., 23:13:48)
  %y   last two digits of year (00..99)
  %Y   year
  %z   +hhmm numeric time zone (e.g., -0400)
  %:z  +hh:mm numeric time zone (e.g., -04:00)
  %::z  +hh:mm:ss numeric time zone (e.g., -04:00:00)
  %:::z  numeric time zone with : to necessary precision (e.g., -04, +05:30)
  %Z   alphabetic time zone abbreviation (e.g., EDT)

By default, date pads numeric fields with zeroes.
The following optional flags may follow '%':

  -  (hyphen) do not pad the field
  _  (underscore) pad with spaces
  0  (zero) pad with zeros
  +  pad with zeros, and put '+' before future years with >4 digits
  ^  use upper case if possible
  #  use opposite case if possible

After any flags comes an optional field width, as a decimal number;
then an optional modifier, which is either
E to use the locale's alternate representations if available, or
O to use the locale's alternate numeric symbols if available.

Examples:
Convert seconds since the epoch (1970-01-01 UTC) to a date
  $ date --date='@2147483647'

Show the time on the west coast of the US (use tzselect(1) to find TZ)
  $ TZ='America/Los_Angeles' date

Show the local time for 9AM next Friday on the west coast of the US
  $ date --date='TZ="America/Los_Angeles" 09:00 next Fri'

GNU coreutils online help: <https://www.gnu.org/software/coreutils/>
Report any translation bugs to <https://translationproject.org/team/>
Full documentation <https://www.gnu.org/software/coreutils/date>
or available locally via: info '(coreutils) date invocation'
"#;

fn cmd_date(_shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut utc = false;
    let mut date_arg: Option<&[u8]> = None;
    let mut fmt: Option<&[u8]> = None;
    let mut shortcut: Option<&'static [u8]> = None;
    let mut k = 1usize;
    let mut opts_done = false;
    while k < cmd.argc {
        let a = cmd.argv[k];
        if !opts_done && a == b"--" {
            opts_done = true;
            k += 1;
            continue;
        }
        if !opts_done && a.len() > 1 && a[0] == b'-' {
            if a.len() > 2 && a[0] == b'-' && a[1] == b'-' {
                let body = &a[2..];
                let eq_at = body.iter().position(|&c| c == b'=');
                let key: &[u8] = match eq_at { Some(q) => &body[..q], None => body };
                let val_part: Option<&[u8]> = match eq_at { Some(q) => Some(&body[q + 1..]), None => None };
                let opts: [&[u8]; 15] = [
                    b"date", b"debug", b"file", b"iso-8601", b"reference",
                    b"rfc-email", b"rfc-822", b"rfc-2822", b"rfc-3339", b"set",
                    b"uct", b"utc", b"universal", b"help", b"version",
                ];
                let (idx, count) = long_resolve_table(key, &opts);
                if count == 0 {
                    puts(out, "date: unrecognized option '");
                    putb(out, a);
                    puts(out, "'\nTry 'date --help' for more information.\n");
                    return 1;
                }
                if count > 1 {
                    long_ambig_msg("date", a, key, &opts, out);
                    return 1;
                }
                let name = opts[idx];
                let no_arg = name == b"debug" || name == b"rfc-822" || name == b"rfc-2822"
                    || name == b"rfc-email" || name == b"uct" || name == b"utc"
                    || name == b"universal" || name == b"help" || name == b"version";
                if eq_at.is_some() && no_arg {
                    puts(out, "date: option '--");
                    putb(out, name);
                    puts(out, "' doesn't allow an argument\nTry 'date --help' for more information.\n");
                    return 1;
                }
                if name == b"help" {
                    out.write(DATE_HELP);
                    return 0;
                }
                if name == b"version" {
                    puts(out, "date (Novus OS nsh) 1.0\n");
                    return 0;
                }
                if name == b"utc" || name == b"universal" || name == b"uct" {
                    utc = true;
                } else if name == b"rfc-email" || name == b"rfc-822" || name == b"rfc-2822" {
                    shortcut = Some(b"%a, %d %b %Y %H:%M:%S %z");
                } else if name == b"debug" {
                    /* no-op compatibility switch */
                } else if name == b"date" || name == b"file" || name == b"reference" || name == b"set" {
                    let val: &[u8];
                    if let Some(v) = val_part {
                        val = v;
                    } else if k + 1 < cmd.argc {
                        k += 1;
                        val = cmd.argv[k];
                    } else {
                        puts(out, "date: option '--");
                        putb(out, name);
                        puts(out, "' requires an argument\nTry 'date --help' for more information.\n");
                        return 1;
                    }
                    if name == b"date" {
                        date_arg = Some(val);
                    } else {
                        puts(out, "date: option '--");
                        putb(out, name);
                        puts(out, "' is not supported in nsh\n");
                        return 1;
                    }
                } else if name == b"iso-8601" {
                    let iso_name: &[u8] = val_part.unwrap_or(b"");
                    match date_iso_format(iso_name) {
                        Some(f) => shortcut = Some(f),
                        None => {
                            puts(out, "date: invalid argument '");
                            putb(out, iso_name);
                            puts(out, "' for '--iso-8601'\n");
                            return 1;
                        }
                    }
                } else if name == b"rfc-3339" {
                    let val: &[u8];
                    if let Some(v) = val_part {
                        val = v;
                    } else if k + 1 < cmd.argc {
                        k += 1;
                        val = cmd.argv[k];
                    } else {
                        puts(out, "date: option '--rfc-3339' requires an argument\nTry 'date --help' for more information.\n");
                        return 1;
                    }
                    shortcut = match val {
                        b"date" => Some(b"%F"),
                        b"seconds" => Some(b"%F %T%:z"),
                        b"ns" => Some(b"%F %T.%N%:z"),
                        _ => {
                            puts(out, "date: invalid argument '");
                            putb(out, val);
                            puts(out, "' for '--rfc-3339'\n");
                            return 1;
                        }
                    };
                }
            } else {
                let mut ci = 1usize;
                while ci < a.len() {
                    let f = a[ci];
                    ci += 1;
                    match f {
                        b'u' => utc = true,
                        b'R' => shortcut = Some(b"%a, %d %b %Y %H:%M:%S %z"),
                        b'd' => {
                            let val: &[u8];
                            if ci < a.len() {
                                val = &a[ci..];
                                ci = a.len();
                            } else if k + 1 < cmd.argc {
                                k += 1;
                                val = cmd.argv[k];
                            } else {
                                puts(out, "date: option requires an argument -- 'd'\nTry 'date --help' for more information.\n");
                                return 1;
                            }
                            date_arg = Some(val);
                        }
                        b'I' => {
                            let name: &[u8] = if ci < a.len() { &a[ci..] } else { b"" };
                            ci = a.len();
                            match date_iso_format(name) {
                                Some(f) => shortcut = Some(f),
                                None => {
                                    puts(out, "date: invalid argument '");
                                    putb(out, name);
                                    puts(out, "' for '--iso-8601'\n");
                                    return 1;
                                }
                            }
                        }
                        _ => {
                            puts(out, "date: invalid option -- '");
                            putc(out, f);
                            puts(out, "'\nTry 'date --help' for more information.\n");
                            return 1;
                        }
                    }
                }
            }
            k += 1;
            continue;
        }
        /* An operand is the +FORMAT string; anything else is an error like
         * GNU date's "extra operand" so a mistyped + is not silently ignored. */
        if a.first() != Some(&b'+') {
            if fmt.is_some() {
                puts(out, "date: extra operand '");
                putb(out, a);
                puts(out, "'\nTry 'date --help' for more information.\n");
                return 1;
            } else if date_arg.is_none() {
                date_arg = Some(a);
            } else {
                puts(out, "date: invalid date '");
                putb(out, a);
                puts(out, "'\n");
                return 1;
            }
        } else if fmt.is_some() {
            puts(out, "date: extra operand '");
            putb(out, a);
            puts(out, "\nTry 'date --help' for more information.\n");
            return 1;
        } else {
            fmt = Some(&a[1..]);
        }
        k += 1;
    }
    let offset_opt = crate::sys::tz_hours();
    let offset_secs = offset_opt.unwrap_or(0) * 3600;
    let now_local = crate::sys::localtime();
    let now_epoch = match now_local.as_ref() {
        Some(t) => date_days_from_civil(t.year as i64, t.month as u32, t.day as u32) * 86400
            + (t.hour as i64 * 3600 + t.minute as i64 * 60 + t.second as i64) - offset_secs,
        None => 0,
    };
    let epoch = if let Some(arg) = date_arg {
        match date_parse_arg(arg, utc, offset_secs, now_epoch) {
            Some(e) => e,
            None => {
                puts(out, "date: invalid date '");
                putb(out, arg);
                puts(out, "'\n");
                return 1;
            }
        }
    } else if now_local.is_some() {
        now_epoch
    } else {
        puts(out, "date: RTC unavailable\n");
        return 1;
    };
    let shown_off = if utc { 0 } else { offset_secs };
    let dt = date_from_epoch(epoch, shown_off);
    let zone: &[u8] = if utc {
        b"UTC"
    } else {
        match offset_opt {
            Some(_) => b"",
            None => b"zone unavailable",
        }
    };
    let effective = fmt.or(shortcut);
    if let Some(f) = effective {
        if utc {
            date_format(out, f, &dt, 0, zone);
        } else if zone.is_empty() {
            /* Local zone string is rendered from the same hours helper the
             * default date line uses, so +08:00 stays "UTC+08:00". */
            let mut zbuf = [0u8; 16];
            let mut zn = 0usize;
            let hours = offset_opt.unwrap_or(0);
            let sign = if hours < 0 { b'-' } else { b'+' };
            zbuf[zn] = b'U'; zn += 1; zbuf[zn] = b'T'; zn += 1; zbuf[zn] = b'C'; zn += 1;
            zbuf[zn] = sign; zn += 1;
            let ah = hours.unsigned_abs();
            zbuf[zn] = b'0' + (ah / 10) as u8; zn += 1;
            zbuf[zn] = b'0' + (ah % 10) as u8; zn += 1;
            zbuf[zn] = b':'; zn += 1; zbuf[zn] = b'0'; zn += 1; zbuf[zn] = b'0'; zn += 1;
            date_format(out, f, &dt, shown_off, to_str(&zbuf[..zn]).as_bytes());
        } else {
            date_format(out, f, &dt, shown_off, zone);
        }
        putc(out, b'\n');
        return 0;
    }
    if !utc {
        /* Preserve the long-standing nsh default line byte-for-byte. */
        let Some(now) = now_local.as_ref() else { return 1; };
        put_dec(out, now.year as u64);
        for (separator, value) in [
            (b'-', now.month), (b'-', now.day), (b' ', now.hour),
            (b':', now.minute), (b':', now.second),
        ] {
            putc(out, separator);
            if value < 10 { putc(out, b'0'); }
            put_dec(out, value as u64);
        }
        putc(out, b' ');
        put_clock_zone(out);
        putc(out, b'\n');
        return 0;
    }
    date_format(out, b"%Y-%m-%d %H:%M:%S UTC", &dt, 0, b"UTC");
    putc(out, b'\n');
    0
}

fn cmd_forktest(_shell: &mut Shell, _cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let child = crate::sys::fork();
    if child == 0 {
        crate::sys::write(b"forktest: child exiting with 7\n");
        crate::sys::exit(7);
    }
    if child < 0 {
        puts(out, "forktest: fork failed\n");
        return 1;
    }
    match crate::sys::wait(child as u64) {
        Ok(code) => {
            puts(out, "forktest: wait returned ");
            if code < 0 {
                putc(out, b'-');
            }
            put_dec(out, code.unsigned_abs() as u64);
            putc(out, b'\n');
            if code == 7 { 0 } else { 1 }
        }
        Err(_) => {
            puts(out, "forktest: wait failed\n");
            1
        }
    }
}

fn cmd_memtest(_shell: &mut Shell, _cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    const LEN: usize = 1024 * 1024;
    let addr = crate::sys::mmap(LEN, crate::sys::PROT_READ | crate::sys::PROT_WRITE);
    let ok = if addr > 0 {
        let ptr = addr as *mut u8;
        let mut valid = true;
        for i in 0..LEN {
            unsafe { ptr.add(i).write_volatile((i ^ (i >> 12)) as u8) };
        }
        for i in 0..LEN {
            valid &= unsafe { ptr.add(i).read_volatile() } == (i ^ (i >> 12)) as u8;
        }
        crate::sys::munmap(addr as u64, LEN) == 0 && valid
    } else {
        false
    };
    puts(out, if ok { "memtest: PASS
" } else { "memtest: FAIL
" });
    if ok { 0 } else { 1 }
}

fn cmd_seektest(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    if cmd.argc != 2 {
        puts(out, "usage: seektest <nonempty file>\n");
        return 2;
    }
    let mut path = [0u8; PATH_MAX];
    let n = shell.abs_path(cmd.argv[1], &mut path);
    let path = to_str(&path[..n]);
    let Some(stat) = fs::stat(path).filter(|s| s.mode == fs::MODE_FILE && s.size > 0) else {
        puts(out, "seektest: expected a nonempty file\n");
        return 1;
    };
    let Some(fd) = fs::open(path, false) else {
        puts(out, "seektest: cannot open file\n");
        return 1;
    };
    let mut first = [0u8; 1];
    let mut again = [0u8; 1];
    let ok = fs::read(fd, &mut first) == 1
        && fs::lseek(fd, -1, fs::SEEK_CUR) == 0
        && fs::read(fd, &mut again) == 1
        && first == again
        && fs::lseek(fd, 0, fs::SEEK_END) == stat.size as i64
        && fs::read(fd, &mut again) == 0
        && fs::lseek(fd, 1, fs::SEEK_END) == stat.size as i64 + 1
        && fs::read(fd, &mut again) == 0
        && fs::lseek(fd, -1, fs::SEEK_SET) == sys::SVC_EINVAL
        && fs::lseek(fd, 0, fs::SEEK_CUR) == stat.size as i64 + 1
        && fs::lseek(fd, 0, fs::SEEK_SET) == 0;
    fs::close(fd);
    puts(out, if ok { "seektest: PASS\n" } else { "seektest: FAIL\n" });
    if ok { 0 } else { 1 }
}

/// Run the native filesystem ABI checks in Ring 3, using a private directory
/// on the writable test root. An existing directory is never reused.
pub fn run_iotest() -> bool {
    use core::fmt::Write;

    const DIR: &str = "/.iotest";
    const FILE: &str = "/.iotest/file";
    const LINK: &str = "/.iotest/link";
    const OTHER: &str = "/.iotest/other";

    struct Serial;
    impl Write for Serial {
        fn write_str(&mut self, s: &str) -> core::fmt::Result {
            sys::console_write(s.as_bytes());
            Ok(())
        }
    }
    struct Fd(u64);
    impl Drop for Fd {
        fn drop(&mut self) { fs::close(self.0); }
    }

    let test = || -> Result<(), (&'static str, i64, i64)> {
        macro_rules! eq {
            ($name:literal, $actual:expr, $expected:expr) => {{
                let actual = $actual;
                let expected = $expected;
                if actual != expected { return Err(($name, actual, expected)); }
            }};
        }
        macro_rules! check {
            ($name:literal, $condition:expr) => {
                eq!($name, i64::from($condition), 1)
            };
        }
        let open = |dir, path, flags| fs::openat(dir, path, flags).map(Fd);
        let open_rc = |dir, path, flags| open(dir, path, flags).err().unwrap_or(0);
        let root = fs::AT_FDCWD;
        let ro = fs::O_RDONLY;
        let wo = fs::O_WRONLY;
        let rw = fs::O_RDWR;
        let create = fs::O_CREAT | fs::O_EXCL;
        eq!("openat missing", open_rc(root, FILE, ro), sys::SVC_ENOENT);
        eq!("open legacy missing", sys::call(8, b"/.iotest/file\0".as_ptr() as u64, 0, 0, 0), sys::SVC_ENOENT);
        eq!("absent after open", open_rc(root, FILE, ro), sys::SVC_ENOENT);
        eq!("openat bad flags", open_rc(root, FILE, 1 << 31), sys::SVC_EINVAL);
        eq!("openat bad path length", sys::call(55, root as u64, b"/\0".as_ptr() as u64, ro as u64, 1), sys::SVC_EINVAL);

        let dir = fs::opendir(DIR).map(Fd).ok_or(("opendir", 0, 1))?;
        let dir_stat = fs::fstat(dir.0).map_err(|rc| ("fstat directory", rc, 0))?;
        check!("directory type", dir_stat.mode == fs::MODE_DIR);
        let fd = open(dir.0 as i64, "file", rw | create)
            .map_err(|rc| ("openat relative create", rc, 0))?;
        eq!("openat exclusive", open_rc(root, FILE, rw | create | fs::O_TRUNC), sys::SVC_EEXIST);
        eq!("openat invalid dirfd", open_rc(i64::MAX, "file", ro), sys::SVC_EBADF);
        eq!("openat nondir fd", open_rc(fd.0 as i64, "file", ro), sys::SVC_ENOTDIR);
        check!("absolute ignores dirfd", open(i64::MAX, FILE, ro).is_ok());

        let mut small = [0xFF; 8];
        eq!("writev", fs::writev(fd.0, &[b"ab", b"", b"cde"]), 5);
        eq!("pread short", fs::pread(fd.0, &mut small, 1), 4);
        check!("pread data and short tail", &small[..5] == b"bcde\xff");
        eq!("pwrite", fs::pwrite(fd.0, b"Z", 2), 1);
        eq!("positioned IO preserves cursor", fs::lseek(fd.0, 0, fs::SEEK_CUR), 5);
        eq!("read EOF", fs::read(fd.0, &mut small), 0);
        eq!("seek SET", fs::lseek(fd.0, 0, fs::SEEK_SET), 0);
        eq!("read zero", fs::read(fd.0, &mut []), 0);
        eq!("read invalid buffer", sys::call(9, fd.0, 0, 1, 0), sys::SVC_EFAULT);
        let (head, tail) = small.split_at_mut(2);
        tail.fill(0xFF);
        eq!("readv short", fs::readv(fd.0, &mut [head, tail]), 5);
        check!("readv scatter", &small == b"abZde\xff\xff\xff");
        eq!("seek CUR", fs::lseek(fd.0, -2, fs::SEEK_CUR), 3);
        eq!("seek END beyond EOF", fs::lseek(fd.0, 3, fs::SEEK_END), 8);
        eq!("read beyond EOF", fs::read(fd.0, &mut small), 0);
        eq!("seek negative", fs::lseek(fd.0, -1, fs::SEEK_SET), sys::SVC_EINVAL);
        eq!("failed seek preserves cursor", fs::lseek(fd.0, 0, fs::SEEK_CUR), 8);
        let stat = fs::fstat(fd.0).map_err(|rc| ("fstat file", rc, 0))?;
        check!("fstat size and type", stat.size == 5 && stat.mode == fs::MODE_FILE);
        eq!("unknown ioctl", fs::ioctl(fd.0, 0xFFFF, 0), sys::SVC_ENOTTY);
        eq!("directory seek", fs::lseek(dir.0, 0, fs::SEEK_SET), sys::SVC_ESPIPE);
        eq!("pwrite overflows file limit", fs::pwrite(fd.0, b"X", i64::MAX), sys::SVC_EFBIG);
        eq!("fsync", fs::fsync(fd.0, false), 0);
        eq!("fdatasync", fs::fsync(fd.0, true), 0);

        let read_fd = open(root, FILE, ro).map_err(|rc| ("openat readonly", rc, 0))?;
        eq!("write readonly fd", fs::write(read_fd.0, b"X"), sys::SVC_EBADF);
        let write_fd = open(root, FILE, wo | fs::O_APPEND)
            .map_err(|rc| ("openat append", rc, 0))?;
        eq!("read writeonly fd", fs::read(write_fd.0, &mut small), sys::SVC_EBADF);
        eq!("seek append fd", fs::lseek(write_fd.0, 0, fs::SEEK_SET), 0);
        eq!("pwrite ignores append", fs::pwrite(write_fd.0, b"A", 0), 1);
        eq!("pwrite append cursor unchanged", fs::lseek(write_fd.0, 0, fs::SEEK_CUR), 0);
        eq!("write appends after seek", fs::write(write_fd.0, b"!"), 1);
        eq!("append cursor", fs::lseek(write_fd.0, 0, fs::SEEK_CUR), 6);
        eq!("append actual bytes", fs::read(read_fd.0, &mut small), 6);
        check!("append content", &small[..6] == b"AbZde!");

        eq!("ftruncate shrink", fs::ftruncate(fd.0, 3), 0);
        eq!("truncate extend", fs::truncate(FILE, 8), 0);
        eq!("truncate preserves cursor", fs::lseek(fd.0, 0, fs::SEEK_CUR), 8);
        eq!("read after truncate", fs::pread(fd.0, &mut small, 0), 8);
        check!("truncate zero extension", &small == b"AbZ\0\0\0\0\0");

        let dup = |fd| match fs::dup(fd) {
            rc if rc < 0 => Err(("dup", rc, 0)),
            fd => Ok(Fd(fd as u64)),
        };
        let copy = dup(fd.0)?;
        eq!("dup shares cursor", fs::lseek(copy.0, -1, fs::SEEK_CUR), 7);
        eq!("seek on duplicate updates original", fs::lseek(fd.0, 0, fs::SEEK_CUR), 7);
        eq!("F_GETFL access", fs::fcntl(fd.0, fs::F_GETFL, 0), rw as i64);
        let status = fs::O_APPEND | fs::O_NONBLOCK;
        eq!("F_SETFL sets shared flags", fs::fcntl(copy.0, fs::F_SETFL, status as u64), 0);
        eq!("F_GETFL shared flags", fs::fcntl(fd.0, fs::F_GETFL, 0), (rw | status) as i64);
        eq!("nonblock regular file still reads EOF", fs::lseek(copy.0, 0, fs::SEEK_END), 8);
        eq!("nonblock regular EOF", fs::read(copy.0, &mut small), 0);
        eq!("F_SETFL clears status", fs::fcntl(fd.0, fs::F_SETFL, 0), 0);
        eq!("clear flags shared", fs::fcntl(copy.0, fs::F_GETFL, 0), rw as i64);
        let min = copy.0;
        let next = fs::fcntl(copy.0, fs::F_DUPFD, min);
        if next < 0 { return Err(("F_DUPFD", next, min as i64 + 1)); }
        let next_fd = Fd(next as u64);
        eq!("F_DUPFD skips occupied minimum", next, min as i64 + 1);
        eq!("dup2 replaces target", fs::dup2(read_fd.0, next_fd.0), next);
        eq!("dup2 self is a no-op", fs::dup2(next_fd.0, next_fd.0), next);
        eq!("dup2 replaced access", fs::fcntl(next_fd.0, fs::F_GETFL, 0), ro as i64);
        drop(read_fd);
        eq!("dup2 survives closing source", fs::lseek(next_fd.0, 0, fs::SEEK_CUR), 6);
        drop(next_fd);
        drop(copy);

        // Move the real directory cursor through two descriptors, then mutate
        // the entries at its current position and finish the same traversal.
        let dir_copy = dup(dir.0)?;
        check!("readdir dot", fs::readdir(dir.0).flatten().is_some_and(|e| e.name() == "."));
        check!("readdir shares cursor", fs::readdir(dir_copy.0).flatten().is_some_and(|e| e.name() == ".."));
        let scratch = open(root, LINK, rw | create).map_err(|rc| ("add directory entry", rc, 0))?;
        drop(scratch);
        check!("delete directory entry during scan", fs::unlink(LINK));
        let scratch = open(root, OTHER, rw | create).map_err(|rc| ("replace directory entry", rc, 0))?;
        drop(scratch);
        let mut seen = 0u8;
        for _ in 0..2 {
            let entry = fs::readdir(dir_copy.0).flatten().ok_or(("read mutated directory", 0, 1))?;
            seen |= match entry.name() { "file" => 1, "other" => 2, _ => 0 };
        }
        eq!("complete mutated directory", seen as i64, 3);
        check!("readdir EOF", matches!(fs::readdir(dir.0), Some(None)));
        check!("cleanup tested directory entry", fs::unlink(OTHER));
        drop(dir_copy);
        drop(dir);
        eq!("rmdir nonempty", fs::rmdir(DIR), sys::SVC_ENOTEMPTY);

        let mut holders: [Option<Fd>; 16] = core::array::from_fn(|_| None);
        for holder in &mut holders {
            match open(root, FILE, ro) {
                Ok(held) => *holder = Some(held),
                Err(sys::SVC_EMFILE) => break,
                Err(rc) => return Err(("fill fd table", rc, sys::SVC_EMFILE)),
            }
        }
        eq!("fd table reaches all 16 slots", holders.iter().flatten().count() as i64 + 2, 16);
        eq!("EMFILE cannot create", open_rc(root, OTHER, rw | create), sys::SVC_EMFILE);
        eq!("EMFILE cannot truncate", open_rc(root, FILE, rw | fs::O_TRUNC), sys::SVC_EMFILE);
        check!("file unchanged by EMFILE", fs::fstat(fd.0).is_ok_and(|st| st.size == 8));
        drop(holders);
        eq!("no entry after EMFILE", open_rc(root, OTHER, ro), sys::SVC_ENOENT);

        let truncate_fd = open(root, FILE, rw | fs::O_TRUNC).map_err(|rc| ("openat trunc", rc, 0))?;
        check!("O_TRUNC empties file", fs::fstat(truncate_fd.0).is_ok_and(|st| st.size == 0));
        let large = [b'x'; fs::IO_MAX + 1];
        eq!("write capped at 4K", fs::write(truncate_fd.0, &large), fs::IO_MAX as i64);
        eq!("writev capped across vectors", fs::writev(truncate_fd.0, &[&large[..2], &large[2..]]), fs::IO_MAX as i64);
        let mut large_read = [0xFF; fs::IO_MAX + 1];
        eq!("read capped at 4K", fs::pread(truncate_fd.0, &mut large_read, 0), fs::IO_MAX as i64);
        check!("read cap preserves tail", large_read[fs::IO_MAX] == 0xFF);
        let (head, tail) = large_read.split_at_mut(2);
        tail.fill(0xFF);
        eq!("readv capped across vectors", fs::readv(fd.0, &mut [head, tail]), fs::IO_MAX as i64);
        check!("readv cap preserves tail", large_read[fs::IO_MAX] == 0xFF);
        drop(truncate_fd);
        drop(write_fd);

        // Use the raw return for close; the ordinary convenience helper only returns bool.
        let first = fs::openat(root, FILE, ro).map_err(|rc| ("open before close", rc, 0))?;
        eq!("close descriptor", sys::call(11, first, 0, 0, 0), 0);
        eq!("double close", sys::call(11, first, 0, 0, 0), sys::SVC_EBADF);
        check!("double close preserves other fd", fs::fstat(fd.0).is_ok());
        drop(fd);
        let second = open(root, FILE, ro).map_err(|rc| ("open after close", rc, 0))?;
        eq!("reuse descriptor", second.0 as i64, first as i64);
        drop(second);
        for _ in 0..256 {
            let cycle = fs::openat(root, FILE, ro).map_err(|rc| ("open in close cycle", rc, 0))?;
            eq!("close in cycle", sys::call(11, cycle, 0, 0, 0), 0);
            eq!("descriptor reused in cycle", cycle as i64, first as i64);
        }

        eq!("hard link", fs::link(FILE, LINK), 0);
        check!("unlink original", fs::unlink(FILE));
        let alias = open(root, LINK, ro).map_err(|rc| ("open remaining hard link", rc, 0))?;
        eq!("hard link keeps data", fs::read(alias.0, &mut small), 8);
        check!("hard link bytes", small == [b'x'; 8]);
        drop(alias);
        let target = open(root, OTHER, rw | create).map_err(|rc| ("create rename target", rc, 0))?;
        drop(target);
        eq!("rename replaces target", fs::rename_code(LINK, OTHER), 0);
        eq!("rename removes source", open_rc(root, LINK, ro), sys::SVC_ENOENT);
        check!("rename target has source bytes", fs::stat(OTHER).is_some_and(|st| st.size == 8192));
        Ok(())
    };

    let ok = if !fs::mkdir(DIR) {
        sys::console_write(b"[iotest] cannot create private directory\n");
        false
    } else {
        let result = test();
        for path in [FILE, LINK, OTHER] {
            let _ = fs::unlink(path);
        }
        let cleanup = fs::rmdir(DIR);
        if let Err((name, actual, expected)) = result {
            let _ = writeln!(Serial, "[iotest] {name}: got {actual}, expected {expected}");
        }
        if cleanup != 0 {
            let _ = writeln!(Serial, "[iotest] cleanup: rmdir returned {cleanup}");
        }
        result.is_ok() && cleanup == 0
    };
    sys::console_write(if ok { b"[iotest] PASS\n" } else { b"[iotest] FAIL\n" });
    ok
}

fn cmd_hwinfo(_shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    if cmd.argc != 1 {
        puts(out, "usage: hwinfo
");
        return 2;
    }
    let mut buf = [0u8; 24577];
    let n = sys::hwcap(&mut buf);
    if n <= 0 {
        puts(out, "hwinfo: cannot read hardware capabilities
");
        return 1;
    }
    out.write(&buf[..n as usize]);
    0
}

pub fn run_hwinfo_selftest() -> bool {
    let mut buf = [0u8; 24577];
    let n = sys::hwcap(&mut buf);
    let ok = n > 0 && buf[n as usize - 1] == NL &&
        buf[..n as usize].windows(20).any(|w| w.starts_with(b"101|1|supported|")) &&
        buf[..n as usize].windows(20).any(|w| w.starts_with(b"113|1|supported|")) &&
        buf[..n as usize].windows(20).any(|w| w.starts_with(b"313|3|supported|")) &&
        buf[..n as usize].windows(20).any(|w| w.starts_with(b"913|9|supported|"));
    sys::console_write(if ok { b"[hwcap] PASS
" } else { b"[hwcap] FAIL
" });
    ok
}

const NL: u8 = 10;

fn cmd_iotest(_shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    if cmd.argc != 1 {
        puts(out, "usage: iotest\n");
        return 2;
    }
    let ok = run_iotest();
    puts(out, if ok { "iotest: PASS\n" } else { "iotest: FAIL (see serial log)\n" });
    if ok { 0 } else { 1 }
}

fn cmd_dmesg(_shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let previous = cmd.argc > 1 && cmd.argv[1] == b"--previous";
    let first = if previous { 2 } else { 1 };
    let lines = match cmd.argc - first {
        0 => Some(20),
        1 => to_str(cmd.argv[first]).parse::<usize>().ok().filter(|&n| n > 0),
        _ => None,
    };
    let Some(mut lines) = lines else {
        puts(out, "usage: dmesg [--previous] [positive line count]\n");
        return 2;
    };
    let mut buf = [0u8; 32769];
    let n = sys::dmesg(&mut buf, previous);
    if n < 0 {
        puts(out, "dmesg: cannot read kernel log\n");
        return 1;
    }

    if previous && n == 0 {
        puts(out, "dmesg: no previous boot log\n");
        return 0;
    }
    let log = &buf[..n as usize];
    let mut start = 0;
    for (i, &byte) in log.iter().enumerate().rev().skip(1) {
        if byte == b'\n' {
            lines -= 1;
            if lines == 0 {
                start = i + 1;
                break;
            }
        }
    }
    for line in log[start..].split_inclusive(|&byte| byte == b'\n') {
        out.write(line);
    }
    if !log.is_empty() && !log.ends_with(b"\n") {
        putc(out, b'\n');
    }
    0
}

pub(super) fn help_print_topic(name: &[u8], out: &mut dyn Sink) -> bool {
    if name == b"update" {
        super::update::puts_help(out);
        return true;
    }
    for (n, body) in TOPICS {
        if n.as_bytes() == name {
            out.write(body.as_bytes());
            return true;
        }
    }
    if BUILTINS.iter().any(|(n, _)| n.as_bytes() == name) {
        puts(out, "Usage: ");
        putb(out, name);
        puts(out, " [ARG]...\n");
        putb(out, name);
        puts(out, " is a Novus OS nsh builtin. Run '");
        putb(out, name);
        puts(out, " --help' for command-specific options.\n");
        return true;
    }
    false
}

fn help_search(word: &[u8], out: &mut dyn Sink) -> i32 {
    if word.is_empty() {
        puts(out, "usage: help -k WORD\n");
        return 2;
    }
    let matches = |s: &str| s.as_bytes().windows(word.len()).any(|w| w.eq_ignore_ascii_case(word));
    let mut found = false;
    for &(name, body) in TOPICS {
        if matches(name) || matches(body) {
            puts(out, name);
            puts(out, " - ");
            puts(out, body.lines().next().unwrap_or_default());
            putc(out, b'\n');
            found = true;
        }
    }
    for &(name, _) in BUILTINS {
        if matches(name) && !TOPICS.iter().any(|&(key, _)| key == name) {
            puts(out, name);
            putc(out, b'\n');
            found = true;
        }
    }
    if found { 0 } else { 1 }
}

/// F1 and the Help menu must never run a user-defined alias.
pub fn help_list_builtins(out: &mut dyn Sink) {
    puts(out, "nsh built-ins:\n");
    for (n, _) in BUILTINS.iter() {
        putb(out, n.as_bytes());
        putc(out, b' ');
    }
    putc(out, b'\n');
    puts(
        out,
        "Pipes (|), redirection (> >> < <<heredoc), command substitution $(...),\nand $VAR expansion are supported. Run `help <name>` or `man <name>` for detailed usage.\n",
    );
    puts(out, "Topics: about licenses shortcuts software backup bsod feedback\n");
    puts(out, "Search with 'help -k WORD'.\n");
}

/// `help [TOPIC]...`: list built-ins, or print the detailed topic for each
/// TOPIC (curated usage text for major commands, one-line summary for other
/// registered built-ins). Unknown topics report an error and status 1.
fn cmd_help(_shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    if cmd.argc > 1 && cmd.argv[1] == b"-k" {
        if cmd.argc != 3 {
            puts(out, "usage: help -k WORD\n");
            return 2;
        }
        return help_search(cmd.argv[2], out);
    }
    if cmd.argc == 1 {
        help_list_builtins(out);
        return 0;
    }
    let mut topics: [&[u8]; MAX_ARGS] = [&[]; MAX_ARGS];
    let mut ntopics = 0usize;
    let mut opt_done = false;
    let mut k = 1usize;
    while k < cmd.argc {
        let a = cmd.argv[k];
        if !opt_done && a == b"--" {
            opt_done = true;
            k += 1;
            continue;
        }
        if !opt_done && a.len() > 1 && a[0] == b'-' {
            if a == b"--help" || a == b"-h" {
                help_print_topic(b"help", out);
                return 0;
            }
            if a == b"--version" || a == b"-V" {
                puts(out, "help (Novus OS nsh) 1.0\n");
                return 0;
            }
            if a.starts_with(b"--") {
                puts(out, "help: --: invalid option\n");
            } else {
                puts(out, "help: -");
                putc(out, a[1]);
                puts(out, ": invalid option\n");
            }
            puts(out, "help: usage: help [TOPIC]...\n");
            return 2;
        }
        if ntopics < MAX_ARGS {
            topics[ntopics] = a;
            ntopics += 1;
        }
        k += 1;
    }
    if ntopics == 0 {
        help_list_builtins(out);
        return 0;
    }
    let mut rc = 0;
    for i in 0..ntopics {
        if i > 0 {
            putc(out, b'\n');
        }
        if !help_print_topic(topics[i], out) {
            puts(out, "help: no help topics match '");
            putb(out, topics[i]);
            puts(out, "'\nTry 'help' to list built-in commands.\n");
            rc = 1;
        }
    }
    rc
}

/// `man [TOPIC]...`: nsh manual pages backed by the same detailed topic table
/// as `help <name>`. Missing or unknown topics are errors with status 1.
fn cmd_man(_shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut topics: [&[u8]; MAX_ARGS] = [&[]; MAX_ARGS];
    let mut ntopics = 0usize;
    let mut opt_done = false;
    let mut k = 1usize;
    while k < cmd.argc {
        let a = cmd.argv[k];
        if !opt_done && a == b"--" {
            opt_done = true;
            k += 1;
            continue;
        }
        if !opt_done && a.len() > 1 && a[0] == b'-' {
            if a == b"--help" || a == b"-h" {
                puts(out, "Usage: man [OPTION]... TOPIC...\nDisplay the nsh manual entry for each TOPIC.\n\n  -h, --help     display this help and exit\n      --version  output version information and exit\n\nTOPIC may be any nsh built-in command; entries are the same as `help <name>`.\n");
                return 0;
            }
            if a == b"--version" || a == b"-V" {
                puts(out, "man (Novus OS nsh) 1.0\n");
                return 0;
            }
            if a.starts_with(b"--") {
                puts(out, "man: unrecognized option '");
                putb(out, a);
                puts(out, "'\nTry 'man --help' for more information.\n");
            } else {
                puts(out, "man: invalid option -- '");
                putc(out, a[1]);
                puts(out, "'\nTry 'man --help' for more information.\n");
            }
            return 1;
        }
        if ntopics < MAX_ARGS {
            topics[ntopics] = a;
            ntopics += 1;
        }
        k += 1;
    }
    if ntopics == 0 {
        puts(out, "man: missing topic\nTry 'man --help' for more information.\n");
        return 1;
    }
    let mut rc = 0;
    for i in 0..ntopics {
        if i > 0 {
            putc(out, b'\n');
        }
        if !help_print_topic(topics[i], out) {
            puts(out, "man: no manual entry for ");
            putb(out, topics[i]);
            putc(out, b'\n');
            rc = 1;
        }
    }
    rc
}

const HISTORY_USAGE: &str = "history: usage: history [-c] [-d offset] [n] or history -anrw [filename] or history -ps arg [arg...]";

fn history_print(shell: &Shell, start: usize, out: &mut dyn Sink) {
    for i in start..shell.history_len() {
        if let Some(line) = shell.history(i) {
            put_dec(out, (i + 1) as u64);
            putc(out, b' ');
            putb(out, line);
            putc(out, b'\n');
        }
    }
}

/// `history [n]`, `history -c`, `history -d offset`: the builtin used to
/// ignore every argument, so `history -c` left every old line in place,
/// `history 1` printed the whole list, and an unknown option succeeded.
fn cmd_history(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    if cmd.argc == 1 {
        history_print(shell, 0, out);
        return 0;
    }
    let a = cmd.argv[1];
    if a == b"--" {
        history_print(shell, 0, out);
        return 0;
    }
    if a.len() > 1 && a[0] == b'-' && a != b"-" {
        if a == b"-c" {
            shell.clear_history();
            return 0;
        }
        if a == b"-d" {
            if cmd.argc < 3 {
                puts(out, "history: -d: option requires an argument\n");
                puts(out, HISTORY_USAGE);
                puts(out, "\n");
                return 2;
            }
            let val = cmd.argv[2];
            let (neg, digits) = if val.first() == Some(&b'-') {
                (true, &val[1..])
            } else if val.first() == Some(&b'+') {
                (false, &val[1..])
            } else {
                (false, val)
            };
            let mut ok = !digits.is_empty();
            let mut n = 0usize;
            for &b in digits {
                if b.is_ascii_digit() {
                    n = n.saturating_mul(10).saturating_add((b - b'0') as usize);
                } else {
                    ok = false;
                    break;
                }
            }
            let len = shell.history_len();
            if !ok || n == 0 {
                puts(out, "history: ");
                putb(out, val);
                puts(out, ": history position out of range\n");
                return 1;
            }
            let idx = if neg {
                if n > len { None } else { Some(len - n) }
            } else if n > len {
                None
            } else {
                Some(n - 1)
            };
            match idx {
                Some(k) if shell.remove_history(k) => return 0,
                _ => {
                    puts(out, "history: ");
                    putb(out, val);
                    puts(out, ": history position out of range\n");
                    return 1;
                }
            }
        }
        puts(out, "history: ");
        if a.starts_with(b"--") {
            puts(out, "--");
        } else {
            putb(out, a);
        }
        puts(out, ": invalid option\n");
        puts(out, HISTORY_USAGE);
        puts(out, "\n");
        return 2;
    }
    let mut ok = !a.is_empty();
    let mut n = 0usize;
    for &b in a {
        if b.is_ascii_digit() {
            n = n.saturating_mul(10).saturating_add((b - b'0') as usize);
        } else {
            ok = false;
            break;
        }
    }
    if !ok {
        puts(out, "history: ");
        putb(out, a);
        puts(out, ": numeric argument required\n");
        return 1;
    }
    let len = shell.history_len();
    history_print(shell, len.saturating_sub(n), out);
    0
}
const HASH_USAGE: &str = "hash: usage: hash [-lr] [-p pathname] [-dt] [name ...]";
const HASH_HELP: &[u8] = b"Usage: hash [-lr] [-p pathname] [-dt] [name ...]\nRemember or display program locations.\n\n  -r        forget all remembered locations\n  -l        list entries in a form reusable as shell input\n  -p PATHNAME NAME  remember PATHNAME for NAME\n  -d NAME   forget NAME\n  -t NAME   print the remembered path for NAME\n";

fn hash_put_hits(out: &mut dyn Sink, mut hits: u32) {
    let mut buf = [b'0'; 10];
    let mut n = 0usize;
    if hits == 0 {
        buf[0] = b'0';
        n = 1;
    } else {
        while hits > 0 && n < buf.len() {
            buf[n] = b'0' + (hits % 10) as u8;
            hits /= 10;
            n += 1;
        }
        buf[..n].reverse();
    }
    for _ in n..4 {
        putc(out, b' ');
    }
    out.write(&buf[..n]);
}

fn hash_list_reusable(shell: &Shell, out: &mut dyn Sink) {
    for i in 0..shell.hash_count() {
        if let Some((name, path, _)) = shell.hash_entry(i) {
            puts(out, "builtin hash -p ");
            putb(out, path);
            putc(out, b' ');
            putb(out, name);
            putc(out, b'\n');
        }
    }
}

/// `hash [-lr] [-p pathname] [-dt] [name ...]`: remember or list command
/// locations. nsh has no PATH search over arbitrary files; builtins and the
/// bundled applications under /Novus/bin are the resolvable command set.
fn cmd_hash(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut reusable_list = false;
    let mut clear_flag = false;
    let mut mode = 0u8; /* 0 = remember, b't' = print path, b'd' = forget */
    let mut names: [&[u8]; MAX_ARGS] = [&[]; MAX_ARGS];
    let mut nnames = 0usize;
    let mut ppaths: [&[u8]; MAX_ARGS] = [&[]; MAX_ARGS];
    let mut pnames: [&[u8]; MAX_ARGS] = [&[]; MAX_ARGS];
    let mut npairs = 0usize;
    let mut opts_done = false;
    let mut i = 1usize;
    while i < cmd.argc {
        let a = cmd.argv[i];
        if !opts_done && a == b"--" {
            opts_done = true;
            i += 1;
            continue;
        }
        if !opts_done && a == b"--help" {
            out.write(HASH_HELP);
            return 0;
        }
        if !opts_done && a == b"--version" {
            puts(out, "hash (Novus OS nsh) 1.0\n");
            return 0;
        }
        if !opts_done && a.len() > 1 && a[0] == b'-' && a != b"-" {
            if a.len() > 2 && a[1] == b'-' {
                puts(out, "hash: --: invalid option\n");
                puts(out, HASH_USAGE);
                puts(out, "\n");
                return 2;
            }
            if a == b"-p" {
                if i + 1 >= cmd.argc {
                    puts(out, "hash: -p: option requires an argument\n");
                    puts(out, HASH_USAGE);
                    puts(out, "\n");
                    return 2;
                }
                if i + 2 >= cmd.argc {
                    /* A lone pathname has no NAME to bind; bash accepts it
                     * and displays the table. */
                    break;
                }
                if npairs < MAX_ARGS {
                    ppaths[npairs] = cmd.argv[i + 1];
                    pnames[npairs] = cmd.argv[i + 2];
                    npairs += 1;
                }
                i += 3;
                continue;
            }
            for &ch in &a[1..] {
                match ch {
                    b'l' => reusable_list = true,
                    b'r' => clear_flag = true,
                    b't' => mode = b't',
                    b'd' => mode = b'd',
                    _ => {
                        puts(out, "hash: -");
                        putc(out, ch);
                        puts(out, ": invalid option\n");
                        puts(out, HASH_USAGE);
                        puts(out, "\n");
                        return 2;
                    }
                }
            }
            i += 1;
            continue;
        }
        if nnames < MAX_ARGS {
            names[nnames] = a;
            nnames += 1;
        }
        i += 1;
    }
    if (mode == b't' || mode == b'd') && nnames == 0 {
        puts(out, "hash: -");
        putc(out, mode);
        puts(out, ": option requires an argument\n");
        return 1;
    }
    if clear_flag {
        shell.hash_clear();
    }
    for k in 0..npairs {
        if !shell.hash_put(pnames[k], ppaths[k]) {
            puts(out, "hash: hash table full\n");
            return 1;
        }
    }
    if reusable_list && nnames == 0 {
        hash_list_reusable(shell, out);
        return 0;
    }
    let mut status = 0;
    for k in 0..nnames {
        let name = names[k];
        if mode == b't' {
            match shell.hash_lookup(name) {
                Some(path) => {
                    putb(out, path);
                    putc(out, b'\n');
                }
                None => {
                    puts(out, "hash: ");
                    putb(out, name);
                    puts(out, ": not found\n");
                    status = 1;
                }
            }
        } else if mode == b'd' {
            if !shell.hash_remove(name) {
                puts(out, "hash: ");
                putb(out, name);
                puts(out, ": not found\n");
                status = 1;
            }
        } else if shell.hash_lookup(name).is_some() || is_builtin(name) {
            /* Already remembered or a builtin: bash leaves builtins out of
             * the table and reports success. */
            continue;
        } else if KNOWN_APPS.iter().any(|a| a.as_bytes() == name) {
            let mut pb = [0u8; HASH_PATH_MAX];
            let pre = SYSAPP_DIR.as_bytes();
            let ext = SYSAPP_EXT.as_bytes();
            let total = pre.len() + 1 + name.len() + ext.len();
            if total < pb.len() {
                let mut n = 0usize;
                pb[..pre.len()].copy_from_slice(pre);
                n += pre.len();
                pb[n] = b'/';
                n += 1;
                pb[n..n + name.len()].copy_from_slice(name);
                n += name.len();
                pb[n..n + ext.len()].copy_from_slice(ext);
                n += ext.len();
                if !shell.hash_put(name, &pb[..n]) {
                    puts(out, "hash: hash table full\n");
                    status = 1;
                }
            } else {
                puts(out, "hash: ");
                putb(out, name);
                puts(out, ": not found\n");
                status = 1;
            }
        } else {
            puts(out, "hash: ");
            putb(out, name);
            puts(out, ": not found\n");
            status = 1;
        }
    }
    if nnames == 0 && !reusable_list && npairs == 0 && !clear_flag {
        if shell.hash_count() == 0 {
            puts(out, "hash: hash table empty\n");
        } else {
            puts(out, "hits\tcommand\n");
            for k in 0..shell.hash_count() {
                if let Some((_, path, hits)) = shell.hash_entry(k) {
                    hash_put_hits(out, hits);
                    putc(out, b'\t');
                    putb(out, path);
                    putc(out, b'\n');
                }
            }
        }
    }
    status
}

fn cmd_true(_shell: &mut Shell, _cmd: &Cmd, _stdin: &mut Stdin, _out: &mut dyn Sink) -> i32 {
    0
}

fn cmd_false(_shell: &mut Shell, _cmd: &Cmd, _stdin: &mut Stdin, _out: &mut dyn Sink) -> i32 {
    1
}

/// `exit [n]`: end the shell (or the `$(...)` currently being expanded) with
/// status `n` (default: the last command's status). nsh had no `exit` at all:
/// `exit 3; echo after` printed "exit: command not found" and then ran the
/// rest of the line, so a script that failed its own check carried straight
/// on with the next statement. A non-numeric operand is refused with status
/// 2, and extra operands are refused without exiting, as bash does.
/// `set [--] [arg...]`: with no arguments list every shell variable as
/// `NAME=value`, sorted the way they are stored; with arguments replace the
/// positional parameters (`set -- a b c` sets `$1`..`$3`, `$#` to 3).
///
/// Options follow bash's letter, cluster and `-o` rules for the subset nsh
/// implements: `-e`/`+e` (errexit, see `run_line_with`), `-u`/`+u` (nounset,
/// see `Shell::opt_u`), `-x`/`+x` (xtrace, see `Shell::trace_command`) and
/// `-o pipefail`/`+o pipefail` (see `run_stages`). `-o` without an argument
/// prints the option table and `+o` prints the equivalent `set` command per
/// option; `-o NAME` with an unknown name is status 2. A bare `-` turns
/// xtrace off and leaves the positional parameters alone. The first word
/// that is not an option (or `--`) starts the positional parameters, so
/// `set a b -e` sets `$1=a $2=b $3=-e`.
fn cmd_set(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    if cmd.argc < 2 {
        for k in 0..shell.var_count() {
            if let Some((n, v)) = shell.var_at(k) {
                putb(out, n);
                putc(out, b'=');
                putb(out, v);
                putc(out, b'\n');
            }
        }
        return 0;
    }
    let mut args: [&[u8]; MAX_ARGS] = [&[]; MAX_ARGS];
    let mut n = 0usize;
    let mut saw_positional = false;
    let saved_e = shell.opt_e;
    let saved_u = shell.opt_u;
    let saved_x = shell.opt_x;
    let mut k = 1usize;
    while k < cmd.argc {
        let a = cmd.argv[k];
        if a == b"--" {
            saw_positional = true;
            k += 1;
            while k < cmd.argc {
                if n < MAX_ARGS {
                    args[n] = cmd.argv[k];
                    n += 1;
                }
                k += 1;
            }
            break;
        }
        if a == b"-" {
            shell.opt_x = false;
            k += 1;
            continue;
        }
        if a.len() > 1 && (a[0] == b'-' || a[0] == b'+') {
            let on = a[0] == b'-';
            let mut j = 1usize;
            while j < a.len() {
                let c = a[j];
                j += 1;
                match c {
                    b'e' => shell.opt_e = on,
                    b'u' => shell.opt_u = on,
                    b'x' => shell.opt_x = on,
                    b'o' => {
                        /* `o` takes an option name: attached (`-opipefail`),
                         * the next word (`-o pipefail`), or none at all, in
                         * which case the current options are printed. */
                        let name: Option<&[u8]> = if j < a.len() {
                            let rest = &a[j..];
                            j = a.len();
                            Some(rest)
                        } else if k + 1 < cmd.argc {
                            k += 1;
                            Some(cmd.argv[k])
                        } else {
                            None
                        };
                        match name {
                            None => {
                                if on {
                                    /* `set -o`: name padded to 15 columns, a
                                     * tab, then `on`/`off`. */
                                    for nm in SHELL_OPT_NAMES {
                                        let val = shell_opt_get(shell, nm).unwrap_or(false);
                                        putb(out, nm);
                                        let pad = if nm.len() < 15 { 15 - nm.len() } else { 1 };
                                        for _ in 0..pad {
                                            putc(out, b' ');
                                        }
                                        putc(out, b'\t');
                                        puts(out, if val { "on" } else { "off" });
                                        putc(out, b'\n');
                                    }
                                } else {
                                    /* `set +o`: one `set -o`/`set +o name`
                                     * line per option, on/off respectively. */
                                    for nm in SHELL_OPT_NAMES {
                                        let val = shell_opt_get(shell, nm).unwrap_or(false);
                                        puts(out, if val { "set -o " } else { "set +o " });
                                        putb(out, nm);
                                        putc(out, b'\n');
                                    }
                                }
                                return 0;
                            }
                            Some(nm) => {
                                if !shell_opt_set(shell, nm, on) {
                                    puts(out, "set: ");
                                    putb(out, nm);
                                    puts(out, ": invalid option name\n");
                                    return 2;
                                }
                            }
                        }
                    }
                    _ => {
                        /* An invalid option aborts without leaving earlier
                         * letters of the same cluster active (set -eq used to
                         * enable errexit and then make the shell exit 2). */
                        shell.opt_e = saved_e;
                        shell.opt_u = saved_u;
                        shell.opt_x = saved_x;
                        puts(out, "set: ");
                        putc(out, a[0]);
                        putc(out, c);
                        puts(out, ": invalid option\n");
                        puts(out, "set: usage: set [-abefhkmnptuvxBCHP] [-o option-name] [--] [arg ...]\n");
                        return 2;
                    }
                }
            }
            k += 1;
            continue;
        }
        /* First non-option word: it and everything after are positional. */
        saw_positional = true;
        while k < cmd.argc {
            if n < MAX_ARGS {
                args[n] = cmd.argv[k];
                n += 1;
            }
            k += 1;
        }
        break;
    }
    if saw_positional {
        shell.set_positional(&args[..n]);
    }
    0
}

/// `shift [n]`: drop the first `n` (default 1) positional parameters.
/// Nothing moves when `n` is greater than `$#` (status 1, "out of range");
/// a non-numeric count is status 2, the way bash reports it.
fn cmd_shift(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    if cmd.argc > 2 {
        puts(out, "shift: too many arguments\n");
        return 1;
    }
    let mut n = 1usize;
    if cmd.argc == 2 {
        let a = cmd.argv[1];
        let mut v = 0usize;
        let digits = if a.first() == Some(&b'+') {
            &a[1..]
        } else if a.first() == Some(&b'-') {
            /* A negative count is a valid number that can never be reached;
             * bash reports it as out of range rather than as a syntax error.
             * Only all-digit tails count as numbers here. */
            if a.len() > 1 && a[1..].iter().all(|b| b.is_ascii_digit()) {
                puts(out, "shift: ");
                putb(out, a);
                puts(out, ": shift count out of range\n");
                return 1;
            }
            puts(out, "shift: ");
            putb(out, a);
            puts(out, ": numeric argument required\n");
            return 2;
        } else {
            a
        };
        if digits.is_empty() || !digits.iter().all(|b| b.is_ascii_digit()) {
            puts(out, "shift: ");
            putb(out, a);
            puts(out, ": numeric argument required\n");
            return 2;
        }
        for &b in digits {
            v = v.saturating_mul(10).saturating_add((b - b'0') as usize);
        }
        n = v;
    }
    if !shell.shift_positional(n) {
        puts(out, "shift: shift count out of range\n");
        return 1;
    }
    0
}

fn cmd_exit(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    if cmd.argc > 2 {
        puts(out, "exit: too many arguments\n");
        return 1;
    }
    if cmd.argc == 1 {
        let c = shell.last & 0xff;
        shell.exit_code = Some(c);
        return c;
    }
    let a = cmd.argv[1];
    let (neg, digits) = if a.first() == Some(&b'-') { (true, &a[1..]) } else { (false, a) };
    if digits.is_empty() || !digits.iter().all(|b| b.is_ascii_digit()) {
        puts(out, "exit: ");
        putb(out, a);
        puts(out, ": numeric argument required\n");
        shell.exit_code = Some(2);
        return 2;
    }
    /* Values wrap modulo 256 like a process exit status; saturate the
     * accumulation so a huge literal cannot overflow. */
    let mut v: u32 = 0;
    for &b in digits {
        v = (v.wrapping_mul(10).wrapping_add((b - b'0') as u32)) & 0xffff_ffff;
    }
    let code = if neg { (0u32.wrapping_sub(v) & 0xff) as i32 } else { (v & 0xff) as i32 };
    shell.exit_code = Some(code);
    code
}

const WHOAMI_HELP: &str = r#"Usage: whoami [OPTION]...
Print the user name associated with the current effective user ID.
Same as id -un.

      --help     display this help and exit
      --version  output version information and exit

GNU coreutils online help: <https://www.gnu.org/software/coreutils/>
Report any translation bugs to <https://translationproject.org/team/>
Full documentation <https://www.gnu.org/software/coreutils/whoami>
or available locally via: info '(coreutils) whoami invocation'
"#;

/// `whoami`: report the single nsh session user, with GNU coreutils 8.32
/// option scanning and diagnostics (permuted operands, unique long-option
/// prefixes, ambiguity candidate lists, and the full help/version paths).
fn cmd_whoami(_shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut operand: Option<&[u8]> = None;
    let mut opt_done = false;
    let mut i = 1usize;
    while i < cmd.argc {
        let a = cmd.argv[i];
        if !opt_done && a == b"--" {
            opt_done = true;
            i += 1;
            continue;
        }
        if !opt_done && a.len() > 1 && a[0] == b'-' && a.starts_with(b"--") {
            let body = &a[2..];
            let eq = body.iter().position(|&c| c == b'=');
            let key = match eq { Some(q) => &body[..q], None => body };
            let cands: [&[u8]; 2] = [b"help", b"version"];
            let mut exact: Option<&[u8]> = None;
            for c in cands.iter() {
                if *c == key { exact = Some(*c); }
            }
            let (name, count) = match exact {
                Some(c) => (c, 1usize),
                None => {
                    let mut hit: Option<&[u8]> = None;
                    let mut n = 0usize;
                    for c in cands.iter() {
                        if c.starts_with(key) { hit = Some(*c); n += 1; }
                    }
                    (hit.unwrap_or(b""), n)
                }
            };
            if count == 0 {
                puts(out, "whoami: unrecognized option '");
                putb(out, a);
                puts(out, "'\nTry 'whoami --help' for more information.\n");
                return 1;
            }
            if count > 1 {
                puts(out, "whoami: option '");
                putb(out, a);
                puts(out, "' is ambiguous; possibilities: '--help' '--version'\n");
                puts(out, "Try 'whoami --help' for more information.\n");
                return 1;
            }
            if eq.is_some() {
                puts(out, "whoami: option '--");
                putb(out, name);
                puts(out, "' doesn't allow an argument\nTry 'whoami --help' for more information.\n");
                return 1;
            }
            if name == b"help" {
                out.write(WHOAMI_HELP.as_bytes());
                return 0;
            }
            puts(out, "whoami (Novus OS nsh) 1.0\n");
            return 0;
        }
        if !opt_done && a.len() > 1 && a[0] == b'-' {
            puts(out, "whoami: invalid option -- '");
            out.write(&[a[1]]);
            puts(out, "'\nTry 'whoami --help' for more information.\n");
            return 1;
        }
        if operand.is_none() {
            operand = Some(a);
        }
        i += 1;
    }
    if let Some(arg) = operand {
        puts(out, "whoami: extra operand '");
        putb(out, arg);
        puts(out, "'\nTry 'whoami --help' for more information.\n");
        return 1;
    }
    puts(out, "user\n");
    0
}

const KILL_NAMES: [&str; 31] = [
    "HUP", "INT", "QUIT", "ILL", "TRAP", "ABRT", "BUS", "FPE",
    "KILL", "USR1", "SEGV", "USR2", "PIPE", "ALRM", "TERM",
    "STKFLT", "CHLD", "CONT", "STOP", "TSTP", "TTIN", "TTOU",
    "URG", "XCPU", "XFSZ", "VTALRM", "PROF", "WINCH", "POLL",
    "PWR", "SYS",
];

const KILL_HELP: &str = r#"Usage: kill [-s SIGSPEC | -n SIGNUM | -SIGSPEC] PID...
   or: kill -l [SIGSPEC...]
Send a signal to each PID (default SIGTERM), or list signal names.

  -s SIGSPEC  send SIGSPEC (signal name or number, 0..31)
  -n SIGNUM   send numeric signal 0..31
  -l, --list  list signal names, or translate SIGSPECs
  -L          synonym for -l
      --help     display this help and exit
      --version  output version information and exit

Signal 0 checks whether each PID exists without sending a signal.
Signals 1..31 follow the Linux numbering used by the Novus kernel.
"#;

const KILL_TRY: &[u8] = b"Try 'kill --help' for more information.\n";

fn kill_parse_u64(s: &[u8]) -> Option<u64> {
    if s.is_empty() { return None; }
    let mut v: u64 = 0;
    for &b in s {
        if !b.is_ascii_digit() { return None; }
        v = v.checked_mul(10)?.checked_add((b - b'0') as u64)?;
    }
    Some(v)
}

fn kill_put_u64(out: &mut dyn Sink, mut n: u64) {
    let mut buf = [0u8; 20];
    let mut i = buf.len();
    if n == 0 {
        out.write(b"0");
        return;
    }
    while n > 0 {
        i -= 1;
        buf[i] = b'0' + (n % 10) as u8;
        n /= 10;
    }
    out.write(&buf[i..]);
}

fn kill_sig_from_name(spec: &[u8]) -> Option<u32> {
    if spec.is_empty() || spec.len() > 15 { return None; }
    let mut up = [0u8; 15];
    for (i, &b) in spec.iter().enumerate() {
        let b = if b >= b'a' && b <= b'z' { b - 32 } else { b };
        if i >= up.len() { return None; }
        up[i] = b;
    }
    let mut name = &up[..spec.len()];
    if name.len() > 3 && &name[..3] == b"SIG" {
        name = &name[3..];
    }
    for (i, n) in KILL_NAMES.iter().enumerate() {
        if name == n.as_bytes() { return Some((i + 1) as u32); }
    }
    match name {
        b"IOT" => Some(6),
        b"CLD" => Some(17),
        b"IO" => Some(29),
        _ => None,
    }
}

/// Parse a signal specification accepted by -s or -SIGSPEC: a number in
/// 0..31 or a signal name with an optional SIG prefix (case-insensitive).
fn kill_parse_sig(spec: &[u8]) -> Option<u32> {
    if let Some(n) = kill_parse_u64(spec) {
        return if n <= 31 { Some(n as u32) } else { None };
    }
    kill_sig_from_name(spec)
}

fn kill_list(out: &mut dyn Sink, specs: &[&[u8]]) -> i32 {
    if specs.is_empty() {
        for (i, name) in KILL_NAMES.iter().enumerate() {
            let num = (i + 1) as u64;
            if num < 10 { putc(out, b' '); }
            kill_put_u64(out, num);
            puts(out, ") SIG");
            puts(out, name);
            putc(out, b'\n');
        }
        return 0;
    }
    let mut rc = 0;
    for spec in specs {
        if let Some(n) = kill_parse_u64(spec) {
            let sig = if n == 0 || n == 128 { Some(0u32) }
                else if n <= 31 { Some(n as u32) }
                else if n > 128 && n <= 128 + 31 { Some((n - 128) as u32) }
                else { None };
            match sig {
                Some(0) => puts(out, "EXIT\n"),
                Some(n) => {
                    puts(out, KILL_NAMES[(n - 1) as usize]);
                    putc(out, b'\n');
                }
                None => {
                    puts(out, "kill: ");
                    putb(out, spec);
                    puts(out, ": invalid signal specification\n");
                    rc = 1;
                }
            }
            continue;
        }
        let mut up = [0u8; 15];
        let ok = !spec.is_empty() && spec.len() <= up.len();
        if ok {
            for (i, &b) in spec.iter().enumerate() {
                up[i] = if b >= b'a' && b <= b'z' { b - 32 } else { b };
            }
        }
        let mut is_exit = false;
        if ok {
            let name = if spec.len() > 3 && &up[..3] == b"SIG" { &up[3..spec.len()] } else { &up[..spec.len()] };
            is_exit = name == b"EXIT";
        }
        if is_exit {
            puts(out, "0\n");
        } else if let Some(n) = kill_sig_from_name(spec) {
            kill_put_u64(out, n as u64);
            putc(out, b'\n');
        } else {
            puts(out, "kill: ");
            putb(out, spec);
            puts(out, ": invalid signal specification\n");
            rc = 1;
        }
    }
    rc
}

fn kill_process_exists(pid: u64) -> bool {
    let mut records = [crate::sys::ProcessInfo::default(); crate::sys::PROCESS_MAX];
    let count = crate::sys::process_list(&mut records);
    if count < 0 { return false; }
    let count = count as usize;
    for record in &records[..count.min(records.len())] {
        if record.pid == pid && record.state != 3 {
            return true;
        }
    }
    false
}

/// `kill`: send signals through SYS_KILL (kernel signal_raise), with the
/// shell-facing subset of the GNU/bash interface. Signal 0 probes liveness
/// through process_list because the kernel rejects sig==0 in signal_raise.
fn cmd_kill(_shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut sig: u32 = 15;
    let mut list_mode = false;
    let mut ops: [&[u8]; MAX_ARGS] = [b""; MAX_ARGS];
    let mut nops = 0usize;
    let mut opt_done = false;
    let mut i = 1usize;
    while i < cmd.argc {
        let a = cmd.argv[i];
        if !opt_done && a == b"--" {
            opt_done = true;
            i += 1;
            continue;
        }
        if !opt_done && a.len() > 1 && a[0] == b'-' {
            if a.starts_with(b"--") {
                let body = &a[2..];
                let eq = body.iter().position(|&c| c == b'=');
                let key = match eq { Some(q) => &body[..q], None => body };
                let cands: [&[u8]; 3] = [b"help", b"version", b"list"];
                let mut exact: Option<&[u8]> = None;
                for c in cands.iter() {
                    if *c == key { exact = Some(*c); }
                }
                let (name, count) = match exact {
                    Some(c) => (c, 1usize),
                    None => {
                        let mut hit: Option<&[u8]> = None;
                        let mut n = 0usize;
                        for c in cands.iter() {
                            if c.starts_with(key) { hit = Some(*c); n += 1; }
                        }
                        (hit.unwrap_or(b""), n)
                    }
                };
                if count == 0 {
                    puts(out, "kill: unrecognized option '");
                    putb(out, a);
                    puts(out, "'\n");
                    out.write(KILL_TRY);
                    return 1;
                }
                if count > 1 {
                    puts(out, "kill: option '");
                    putb(out, a);
                    puts(out, "' is ambiguous; possibilities: '--help' '--version' '--list'\n");
                    out.write(KILL_TRY);
                    return 1;
                }
                if eq.is_some() {
                    puts(out, "kill: option '--");
                    putb(out, name);
                    puts(out, "' doesn't allow an argument\n");
                    out.write(KILL_TRY);
                    return 1;
                }
                if name == b"help" {
                    out.write(KILL_HELP.as_bytes());
                    return 0;
                }
                if name == b"version" {
                    puts(out, "kill (Novus OS nsh) 1.0\n");
                    return 0;
                }
                list_mode = true;
                i += 1;
                while i < cmd.argc {
                    let x = cmd.argv[i];
                    if nops < MAX_ARGS { ops[nops] = x; nops += 1; }
                    i += 1;
                }
                break;
            }
            if a == b"-l" || a == b"-L" {
                list_mode = true;
                i += 1;
                while i < cmd.argc {
                    let x = cmd.argv[i];
                    if nops < MAX_ARGS { ops[nops] = x; nops += 1; }
                    i += 1;
                }
                break;
            }
            if a == b"-s" || a == b"-n" {
                let opt = a[1];
                if i + 1 >= cmd.argc {
                    puts(out, "kill: option requires an argument -- '");
                    putc(out, opt);
                    puts(out, "'\n");
                    out.write(KILL_TRY);
                    return 1;
                }
                let spec = cmd.argv[i + 1];
                let parsed = if opt == b's' {
                    kill_parse_sig(spec)
                } else {
                    match kill_parse_u64(spec) {
                        Some(n) if n <= 31 => Some(n as u32),
                        _ => None,
                    }
                };
                match parsed {
                    Some(n) => sig = n,
                    None => {
                        puts(out, "kill: ");
                        putb(out, spec);
                        puts(out, ": invalid signal specification\n");
                        return 1;
                    }
                }
                i += 2;
                continue;
            }
            if a.starts_with(b"-s") && a.len() > 2 {
                match kill_parse_sig(&a[2..]) {
                    Some(n) => sig = n,
                    None => {
                        puts(out, "kill: ");
                        putb(out, a);
                        puts(out, ": invalid signal specification\n");
                        return 1;
                    }
                }
                i += 1;
                continue;
            }
            if a.starts_with(b"-n") && a.len() > 2 {
                match kill_parse_u64(&a[2..]) {
                    Some(n) if n <= 31 => sig = n as u32,
                    _ => {
                        puts(out, "kill: ");
                        putb(out, a);
                        puts(out, ": invalid signal specification\n");
                        return 1;
                    }
                }
                i += 1;
                continue;
            }
            match kill_parse_sig(&a[1..]) {
                Some(n) => {
                    sig = n;
                    i += 1;
                    continue;
                }
                None => {
                    puts(out, "kill: ");
                    if a.first() == Some(&b'-') {
                        putb(out, &a[1..]);
                    } else {
                        putb(out, a);
                    }
                    puts(out, ": invalid signal specification\n");
                    return 1;
                }
            }
        }
        if nops < MAX_ARGS { ops[nops] = a; nops += 1; }
        i += 1;
    }
    if list_mode {
        return kill_list(out, &ops[..nops]);
    }
    if nops == 0 {
        puts(out, "kill: missing PID operand\n");
        out.write(KILL_TRY);
        return 1;
    }
    let mut rc = 0;
    for &arg in &ops[..nops] {
        let pid = match kill_parse_u64(arg) {
            Some(p) if p > 0 => p,
            _ => {
                puts(out, "kill: ");
                putb(out, arg);
                puts(out, ": invalid process ID\n");
                rc = 1;
                continue;
            }
        };
        let ok = if sig == 0 {
            kill_process_exists(pid)
        } else {
            crate::sys::kill(pid, sig) == 0
        };
        if !ok {
            puts(out, "kill: (");
            kill_put_u64(out, pid);
            puts(out, "): No such process\n");
            rc = 1;
        }
    }
    rc
}

static MKTEMP_STATE: core::sync::atomic::AtomicU64 = core::sync::atomic::AtomicU64::new(0x9e3779b97f4a7c15);

fn mktemp_fill(seed: u64, count: usize) -> u64 {
    let mut x = seed | 1;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    let _ = count;
    x
}

/// `mktemp [-d] [-u] [-q] [-t] [-p DIR] [--suffix=SUF] [--tmpdir[=DIR]] [TEMPLATE]`:
/// create a unique temporary file or directory (or only print a name with -u)
/// using the VFS's O_EXCL creation so an existing path is never overwritten.
const MKTEMP_HELP: &str = r#"Usage: mktemp [OPTION]... [TEMPLATE]
Create a temporary file or directory, safely, and print its name.
TEMPLATE must contain at least 3 consecutive 'X's in last component.
If TEMPLATE is not specified, use tmp.XXXXXXXXXX, and --tmpdir is implied.
Files are created u+rw, and directories u+rwx, minus umask restrictions.

  -d, --directory     create a directory, not a file
  -u, --dry-run       do not create anything; merely print a name (unsafe)
  -q, --quiet         suppress diagnostics about file/dir-creation failure
      --suffix=SUFF   append SUFF to TEMPLATE; SUFF must not contain a slash.
                        This option is implied if TEMPLATE does not end in X
  -p DIR, --tmpdir[=DIR]  interpret TEMPLATE relative to DIR; if DIR is not
                        specified, use $TMPDIR if set, else /tmp.  With
                        this option, TEMPLATE must not be an absolute name;
                        unlike with -t, TEMPLATE may contain slashes, but
                        mktemp creates only the final component
  -t                  interpret TEMPLATE as a single file name component,
                        relative to a directory: $TMPDIR, if set; else the
                        directory specified via -p; else /tmp [deprecated]
      --help     display this help and exit
      --version  output version information and exit

GNU coreutils online help: <https://www.gnu.org/software/coreutils/>
Report any translation bugs to <https://translationproject.org/team/>
Full documentation <https://www.gnu.org/software/coreutils/mktemp>
or available locally via: info '(coreutils) mktemp invocation'
"#;

/* GNU mktemp 8.32 longopts, in declaration order (used for ambiguity lists). */
const MKTEMP_LONG_OPTS: &[(&str, u8)] = &[
    ("directory", b'd'),
    ("quiet", b'q'),
    ("dry-run", b'u'),
    ("suffix", b's'),
    ("tmpdir", b'p'),
    ("help", 0x80),
    ("version", 0x81),
];

fn mktemp_try(out: &mut dyn Sink) {
    puts(out, "Try 'mktemp --help' for more information.\n");
}

fn cmd_mktemp(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut dir_mode = false;
    let mut dry_run = false;
    let mut quiet = false;
    let mut use_tmpdir = false;
    let mut single_component = false;
    let mut dir_arg: Option<&[u8]> = None;
    let mut suffix: Option<&[u8]> = None;
    let mut tmpl: Option<&[u8]> = None;
    let mut k = 1usize;
    let mut opts_done = false;
    while k < cmd.argc {
        let a = cmd.argv[k];
        if !opts_done && a == b"--" {
            opts_done = true;
            k += 1;
            continue;
        }
        if !opts_done && a.len() > 2 && a[0] == b'-' && a[1] == b'-' {
            let rest = &a[2..];
            let (key, eq_val) = match rest.iter().position(|&c| c == b'=') {
                Some(q) => (&rest[..q], Some(&rest[q + 1..])),
                None => (rest, None),
            };
            let mut found: Option<(&str, u8)> = None;
            let mut count = 0usize;
            for &(name, code) in MKTEMP_LONG_OPTS {
                if name.as_bytes().starts_with(key) {
                    found = Some((name, code));
                    count += 1;
                }
            }
            if count > 1 {
                puts(out, "mktemp: option '");
                putb(out, a);
                puts(out, "' is ambiguous; possibilities:");
                for &(name, _) in MKTEMP_LONG_OPTS {
                    if name.as_bytes().starts_with(key) {
                        puts(out, " '--");
                        puts(out, name);
                        puts(out, "'");
                    }
                }
                puts(out, "\n");
                mktemp_try(out);
                return 1;
            }
            let Some((name, code)) = found else {
                puts(out, "mktemp: unrecognized option '");
                putb(out, a);
                puts(out, "'\n");
                mktemp_try(out);
                return 1;
            };
            if code == b's' {
                let val = if let Some(v) = eq_val {
                    v
                } else if k + 1 < cmd.argc {
                    k += 1;
                    cmd.argv[k]
                } else {
                    puts(out, "mktemp: option '--suffix' requires an argument\n");
                    mktemp_try(out);
                    return 1;
                };
                suffix = Some(val);
            } else if code == b'p' {
                use_tmpdir = true;
                dir_arg = eq_val;
            } else {
                if eq_val.is_some() {
                    puts(out, "mktemp: option '--");
                    puts(out, name);
                    puts(out, "' doesn't allow an argument\n");
                    mktemp_try(out);
                    return 1;
                }
                match code {
                    b'd' => dir_mode = true,
                    b'q' => quiet = true,
                    b'u' => dry_run = true,
                    0x80 => {
                        puts(out, MKTEMP_HELP);
                        return 0;
                    }
                    0x81 => {
                        puts(out, "mktemp (Novus OS nsh) 1.0\n");
                        return 0;
                    }
                    _ => {}
                }
            }
            k += 1;
            continue;
        }
        if !opts_done && a.len() > 1 && a[0] == b'-' {
            let mut ai = 1usize;
            while ai < a.len() {
                match a[ai] {
                    b'd' => dir_mode = true,
                    b'u' => dry_run = true,
                    b'q' => quiet = true,
                    b't' => { use_tmpdir = true; single_component = true; dir_arg = None; }
                    b'p' => {
                        use_tmpdir = true;
                        if ai + 1 < a.len() {
                            dir_arg = Some(&a[ai + 1..]);
                            break;
                        }
                        if k + 1 >= cmd.argc {
                            puts(out, "mktemp: option requires an argument -- 'p'\n");
                            mktemp_try(out);
                            return 1;
                        }
                        dir_arg = Some(cmd.argv[k + 1]);
                        k += 1;
                        break;
                    }
                    f => {
                        puts(out, "mktemp: invalid option -- '");
                        putc(out, f);
                        puts(out, "'\n");
                        mktemp_try(out);
                        return 1;
                    }
                }
                ai += 1;
            }
            k += 1;
            continue;
        }
        if tmpl.is_some() {
            puts(out, "mktemp: too many templates\n");
            mktemp_try(out);
            return 1;
        }
        tmpl = Some(a);
        k += 1;
    }
    let default_tmpl: &[u8] = b"tmp.XXXXXXXXXX";
    let base_tmpl = tmpl.unwrap_or(default_tmpl);
    if single_component && base_tmpl.contains(&b'/') {
        puts(out, "mktemp: invalid template, '");
        putb(out, base_tmpl);
        puts(out, "', contains directory separator\n");
        return 1;
    }
    if use_tmpdir && tmpl.is_some() && base_tmpl.first() == Some(&b'/') {
        puts(out, "mktemp: invalid template, '");
        putb(out, base_tmpl);
        puts(out, "'; with --tmpdir, it may not be absolute\n");
        return 1;
    }
    if let Some(suf) = suffix {
        if base_tmpl.last() != Some(&b'X') {
            puts(out, "mktemp: with --suffix, template '");
            putb(out, base_tmpl);
            puts(out, "' must end in X\n");
            return 1;
        }
        if suf.contains(&b'/') {
            puts(out, "mktemp: invalid suffix '");
            putb(out, suf);
            puts(out, "', contains directory separator\n");
            return 1;
        }
    }
    /* Build the template with optional directory prefix and suffix. */
    let mut full = [0u8; PATH_MAX];
    let mut fl = 0usize;
    let mut dir_buf = [0u8; PATH_MAX];
    let mut prefix: Option<&[u8]> = None;
    if let Some(d) = dir_arg {
        prefix = Some(d);
    } else if use_tmpdir || tmpl.is_none() {
        /* Prefer $TMPDIR, then the writable scratch dirs the shell uses for
         * pipeline spills (/temp on the Novus image, /tmp elsewhere, /). */
        let env_dir = if use_tmpdir { shell.get_var(b"TMPDIR") } else { None };
        let t = match env_dir {
            Some(v) if !v.is_empty() => v,
            _ => {
                if fs::stat("/temp").map_or(false, |st| st.mode == fs::MODE_DIR) {
                    b"/temp" as &[u8]
                } else if fs::stat("/tmp").map_or(false, |st| st.mode == fs::MODE_DIR) {
                    b"/tmp" as &[u8]
                } else {
                    b"/" as &[u8]
                }
            }
        };
        let n = t.len().min(dir_buf.len());
        dir_buf[..n].copy_from_slice(&t[..n]);
        prefix = Some(&dir_buf[..n]);
    }
    if let Some(p) = prefix {
        if p.len() + 1 >= full.len() { puts(out, "mktemp: template too long\n"); return 1; }
        full[..p.len()].copy_from_slice(p);
        fl = p.len();
        if fl == 0 || full[fl - 1] != b'/' {
            full[fl] = b'/';
            fl += 1;
        }
    }
    let tpl_part = base_tmpl;
    if fl + tpl_part.len() + suffix.map_or(0, |v| v.len()) >= full.len() {
        puts(out, "mktemp: template too long\n");
        return 1;
    }
    full[fl..fl + tpl_part.len()].copy_from_slice(tpl_part);
    fl += tpl_part.len();
    let base_len_without_suffix = fl;
    if let Some(suf) = suffix {
        full[fl..fl + suf.len()].copy_from_slice(suf);
        fl += suf.len();
    }
    /* Find the last run of X's in the template (before an explicit suffix)
     * and require at least three.  Suffix after the last X is kept. */
    let scan_end = if suffix.is_some() { base_len_without_suffix } else { fl };
    let mut run_end = 0usize;
    let mut run_start = 0usize;
    let mut i = scan_end;
    while i > 0 {
        if full[i - 1] == b'X' {
            run_end = i;
            let mut s = i - 1;
            while s > 0 && full[s - 1] == b'X' { s -= 1; }
            run_start = s;
            break;
        }
        i -= 1;
    }
    let run_len = run_end - run_start;
    if run_len < 3 {
        puts(out, "mktemp: too few X's in template '");
        putb(out, base_tmpl);
        puts(out, "'\n");
        return 1;
    }
    const ALPHA: &[u8] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
    let use_order = core::sync::atomic::Ordering::Relaxed;
    let mut status = 1;
    let mut fail_err: Option<i64> = None;
    for attempt in 0..128u64 {
        if attempt > 0 {
            let prev = MKTEMP_STATE.load(use_order);
            MKTEMP_STATE.store(mktemp_fill(prev, run_len), use_order);
        }
        let mut state = MKTEMP_STATE.load(use_order);
        for j in 0..run_len {
            state = mktemp_fill(state, run_len);
            full[run_start + j] = ALPHA[(state as usize) % ALPHA.len()];
        }
        MKTEMP_STATE.store(state, use_order);
        let path = to_str(&full[..fl]);
        if dry_run {
            if fs::stat(path).is_none() {
                putb(out, &full[..fl]);
                putc(out, b'\n');
                return 0;
            }
            continue;
        }
        if dir_mode {
            let code = fs::mkdir_code(path);
            if code == 0 {
                putb(out, &full[..fl]);
                putc(out, b'\n');
                return 0;
            }
            if code != crate::sys::SVC_EEXIST {
                fail_err = Some(code);
                break;
            }
        } else {
            match fs::openat(fs::AT_FDCWD, path, fs::O_WRONLY | fs::O_CREAT | fs::O_EXCL) {
                Ok(fd) => {
                    fs::close(fd);
                    putb(out, &full[..fl]);
                    putc(out, b'\n');
                    return 0;
                }
                Err(code) => {
                    if code != crate::sys::SVC_EEXIST {
                        fail_err = Some(code);
                        break;
                    }
                }
            }
        }
        status = 1;
    }
    if !quiet {
        puts(out, "mktemp: failed to create ");
        puts(out, if dir_mode { "directory" } else { "file" });
        puts(out, " via template '");
        putb(out, &full[..fl]);
        puts(out, "': ");
        puts(out, super::csplit::errno_text(fail_err.unwrap_or(crate::sys::SVC_EEXIST)));
        puts(out, "\n");
    }
    status
}

fn uname_field(out: &mut dyn Sink, field: &str, first: &mut bool) {
    if !*first {
        putc(out, b' ');
    }
    puts(out, field);
    *first = false;
}

/// Options of GNU uname 8.32 in longopts order, including the historical
/// `--sysname` / `--release` aliases that still appear in ambiguity lists.
const UNAME_LONG_OPTS: &[(&str, u8)] = &[
    ("all", b'a'),
    ("kernel-name", b's'),
    ("sysname", b's'),
    ("nodename", b'n'),
    ("kernel-release", b'r'),
    ("release", b'r'),
    ("kernel-version", b'v'),
    ("machine", b'm'),
    ("processor", b'p'),
    ("hardware-platform", b'i'),
    ("operating-system", b'o'),
    ("help", 0x80),
    ("version", 0x81),
];

const UNAME_HELP: &str = r#"Usage: uname [OPTION]...
Print certain system information.  With no OPTION, same as -s.

  -a, --all                print all information, in the following order,
                             except omit -p and -i if unknown:
  -s, --kernel-name        print the kernel name
  -n, --nodename           print the network node hostname
  -r, --kernel-release     print the kernel release
  -v, --kernel-version     print the kernel version
  -m, --machine            print the machine hardware name
  -p, --processor          print the processor type (non-portable)
  -i, --hardware-platform  print the hardware platform (non-portable)
  -o, --operating-system   print the operating system
      --help     display this help and exit
      --version  output version information and exit

GNU coreutils online help: <https://www.gnu.org/software/coreutils/>
Report any translation bugs to <https://translationproject.org/team/>
Full documentation <https://www.gnu.org/software/coreutils/uname>
or available locally via: info '(coreutils) uname invocation'
"#;

/// `uname [-asnrvmpio]`: report the Novus OS identity. The kernel release is
/// the OS version from VERSION, and machine/processor/hardware-platform are
/// x86_64 (the only target this userspace is built for).
///
/// Option parsing follows GNU coreutils 8.32 getopt_long: long options accept
/// unique prefixes, ambiguities list every matching long name in longopts
/// order (aliases included), `--opt=arg` is rejected with a "doesn't allow an
/// argument" diagnostic, and operands are checked after scanning all options
/// (GNU permutation), so `uname x --help` still prints help.
fn cmd_uname(_shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut bits = 0u16;
    let mut any = false;
    let mut ops: [&[u8]; MAX_ARGS] = [&[]; MAX_ARGS];
    let mut nops = 0usize;
    let mut k = 1usize;
    let mut opt_done = false;
    while k < cmd.argc {
        let a = cmd.argv[k];
        if !opt_done && a == b"--" {
            opt_done = true;
            k += 1;
            continue;
        }
        if !opt_done && a.len() > 1 && a[0] == b'-' {
            if a.starts_with(b"--") {
                let body = &a[2..];
                let eq = body.iter().position(|&c| c == b'=');
                let key = match eq { Some(p) => &body[..p], None => body };
                let mut count = 0usize;
                let mut found = 0usize;
                let mut exact = usize::MAX;
                for (i, (name, _)) in UNAME_LONG_OPTS.iter().enumerate() {
                    if name.as_bytes() == key {
                        exact = i;
                    }
                }
                if exact != usize::MAX {
                    count = 1;
                    found = exact;
                } else {
                    for (i, (name, _)) in UNAME_LONG_OPTS.iter().enumerate() {
                        if name.as_bytes().starts_with(key) {
                            count += 1;
                            found = i;
                        }
                    }
                }
                if count == 0 {
                    puts(out, "uname: unrecognized option '");
                    putb(out, a);
                    puts(out, "'\nTry 'uname --help' for more information.\n");
                    return 1;
                }
                if count > 1 {
                    puts(out, "uname: option '");
                    putb(out, a);
                    puts(out, "' is ambiguous; possibilities:");
                    for (name, _) in UNAME_LONG_OPTS.iter() {
                        if name.as_bytes().starts_with(key) {
                            puts(out, " '--");
                            putb(out, name.as_bytes());
                            putc(out, b'\'');
                        }
                    }
                    puts(out, "\nTry 'uname --help' for more information.\n");
                    return 1;
                }
                let (cname, cid) = UNAME_LONG_OPTS[found];
                if eq.is_some() {
                    puts(out, "uname: option '--");
                    putb(out, cname.as_bytes());
                    puts(out, "' doesn't allow an argument\nTry 'uname --help' for more information.\n");
                    return 1;
                }
                if cid == 0x80 {
                    out.write(UNAME_HELP.as_bytes());
                    return 0;
                }
                if cid == 0x81 {
                    puts(out, "uname (Novus OS nsh) 1.0\n");
                    return 0;
                }
                let bit = match cid {
                    b'a' => 0x1ff,
                    b's' => 1,
                    b'n' => 2,
                    b'r' => 4,
                    b'v' => 8,
                    b'm' => 16,
                    b'p' => 32,
                    b'i' => 64,
                    b'o' => 128,
                    _ => 0,
                };
                bits |= bit;
                any = true;
                k += 1;
                continue;
            }
            for &f in &a[1..] {
                let bit = match f {
                    b'a' => 0x1ff,
                    b's' => 1,
                    b'n' => 2,
                    b'r' => 4,
                    b'v' => 8,
                    b'm' => 16,
                    b'p' => 32,
                    b'i' => 64,
                    b'o' => 128,
                    _ => {
                        puts(out, "uname: invalid option -- '");
                        putc(out, f);
                        puts(out, "'\nTry 'uname --help' for more information.\n");
                        return 1;
                    }
                };
                bits |= bit;
                any = true;
            }
            k += 1;
            continue;
        }
        if nops < MAX_ARGS {
            ops[nops] = a;
            nops += 1;
        }
        k += 1;
    }
    if nops > 0 {
        puts(out, "uname: extra operand '");
        putb(out, ops[0]);
        puts(out, "'\nTry 'uname --help' for more information.\n");
        return 1;
    }
    if !any {
        bits = 1;
    }
    let mut first = true;
    if bits & 1 != 0 { uname_field(out, "NovusOS", &mut first); }
    if bits & 2 != 0 { uname_field(out, "novus", &mut first); }
    if bits & 4 != 0 { uname_field(out, env!("NOVUS_VERSION"), &mut first); }
    if bits & 8 != 0 { uname_field(out, env!("NOVUS_VERSION_NAME"), &mut first); }
    if bits & 16 != 0 { uname_field(out, "x86_64", &mut first); }
    if bits & 32 != 0 { uname_field(out, "x86_64", &mut first); }
    if bits & 64 != 0 { uname_field(out, "x86_64", &mut first); }
    if bits & 128 != 0 { uname_field(out, "NovusOS", &mut first); }
    putc(out, b'\n');
    0
}

/// Options of GNU id 8.32 in longopts order.
const ID_LONG_OPTS: &[(&str, u8)] = &[
    ("context", b'Z'),
    ("group", b'g'),
    ("groups", b'G'),
    ("name", b'n'),
    ("real", b'r'),
    ("user", b'u'),
    ("zero", b'z'),
    ("help", 0x80),
    ("version", 0x81),
];

const ID_HELP: &str = r#"Usage: id [OPTION]... [USER]...
Print user and group information for each specified USER,
or (when USER omitted) for the current user.

  -a             ignore, for compatibility with other versions
  -Z, --context  print only the security context of the process
  -g, --group    print only the effective group ID
  -G, --groups   print all group IDs
  -n, --name     print a name instead of a number, for -ugG
  -r, --real     print the real ID instead of the effective ID, with -ugG
  -u, --user     print only the effective user ID
  -z, --zero     delimit entries with NUL characters, not whitespace;
                   not permitted in default format
      --help     display this help and exit
      --version  output version information and exit

Without any OPTION, print some useful set of identified information.

GNU coreutils online help: <https://www.gnu.org/software/coreutils/>
Report any translation bugs to <https://translationproject.org/team/>
Full documentation <https://www.gnu.org/software/coreutils/id>
or available locally via: info '(coreutils) id invocation'
"#;

/// `id`: this session has one user ("user", uid/gid 1000), matching whoami
/// and $USER. Supports -u/-g/-G with -n/-r/-z, accepts -a for compatibility,
/// processes every USER operand like GNU id, and aligns option parsing with
/// GNU coreutils 8.32 (long prefixes, ambiguity lists, --help/--version).
fn cmd_id(_shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut mode = 0u8; // 0 full line, 1 user, 2 group, 3 groups
    let mut name = false;
    let mut real = false;
    let mut zero = false;
    let mut multi = false;
    let mut ops: [&[u8]; MAX_ARGS] = [&[]; MAX_ARGS];
    let mut nops = 0usize;
    let mut k = 1usize;
    let mut opt_done = false;
    while k < cmd.argc {
        let a = cmd.argv[k];
        if !opt_done && a == b"--" {
            opt_done = true;
            k += 1;
            continue;
        }
        if !opt_done && a.len() > 1 && a[0] == b'-' {
            if a.starts_with(b"--") {
                let body = &a[2..];
                let eq = body.iter().position(|&c| c == b'=');
                let key = match eq { Some(p) => &body[..p], None => body };
                let mut count = 0usize;
                let mut found = 0usize;
                let mut exact = usize::MAX;
                for (i, (oname, _)) in ID_LONG_OPTS.iter().enumerate() {
                    if oname.as_bytes() == key {
                        exact = i;
                    }
                }
                if exact != usize::MAX {
                    count = 1;
                    found = exact;
                } else {
                    for (i, (oname, _)) in ID_LONG_OPTS.iter().enumerate() {
                        if oname.as_bytes().starts_with(key) {
                            count += 1;
                            found = i;
                        }
                    }
                }
                if count == 0 {
                    puts(out, "id: unrecognized option '");
                    putb(out, a);
                    puts(out, "'\nTry 'id --help' for more information.\n");
                    return 1;
                }
                if count > 1 {
                    puts(out, "id: option '");
                    putb(out, a);
                    puts(out, "' is ambiguous; possibilities:");
                    for (oname, _) in ID_LONG_OPTS.iter() {
                        if oname.as_bytes().starts_with(key) {
                            puts(out, " '--");
                            putb(out, oname.as_bytes());
                            putc(out, b'\'');
                        }
                    }
                    puts(out, "\nTry 'id --help' for more information.\n");
                    return 1;
                }
                let (cname, cid) = ID_LONG_OPTS[found];
                if eq.is_some() {
                    puts(out, "id: option '--");
                    putb(out, cname.as_bytes());
                    puts(out, "' doesn't allow an argument\nTry 'id --help' for more information.\n");
                    return 1;
                }
                if cid == 0x80 {
                    out.write(ID_HELP.as_bytes());
                    return 0;
                }
                if cid == 0x81 {
                    puts(out, "id (Novus OS nsh) 1.0\n");
                    return 0;
                }
                match cid {
                    b'Z' => {
                        puts(out, "id: --context (-Z) works only on an SELinux-enabled kernel\n");
                        return 1;
                    }
                    b'u' => { if mode != 0 && mode != 1 { multi = true; } else { mode = 1; } }
                    b'g' => { if mode != 0 && mode != 2 { multi = true; } else { mode = 2; } }
                    b'G' => { if mode != 0 && mode != 3 { multi = true; } else { mode = 3; } }
                    b'n' => name = true,
                    b'r' => real = true,
                    b'z' => zero = true,
                    _ => {}
                }
                k += 1;
                continue;
            }
            for &f in &a[1..] {
                match f {
                    b'a' => {}
                    b'Z' => {
                        puts(out, "id: --context (-Z) works only on an SELinux-enabled kernel\n");
                        return 1;
                    }
                    b'u' => { if mode != 0 && mode != 1 { multi = true; } else { mode = 1; } }
                    b'g' => { if mode != 0 && mode != 2 { multi = true; } else { mode = 2; } }
                    b'G' => { if mode != 0 && mode != 3 { multi = true; } else { mode = 3; } }
                    b'n' => name = true,
                    b'r' => real = true,
                    b'z' => zero = true,
                    _ => {
                        puts(out, "id: invalid option -- '");
                        putc(out, f);
                        puts(out, "'\nTry 'id --help' for more information.\n");
                        return 1;
                    }
                }
            }
            k += 1;
            continue;
        }
        if nops < MAX_ARGS {
            ops[nops] = a;
            nops += 1;
        }
        k += 1;
    }
    if multi {
        puts(out, "id: cannot print \"only\" of more than one choice\n");
        return 1;
    }
    if mode == 0 {
        if name || real {
            puts(out, "id: cannot print only names or real IDs in default format\n");
            return 1;
        }
        if zero {
            puts(out, "id: option --zero not permitted in default format\n");
            return 1;
        }
    }
    let delim = if zero { b'\0' } else { b'\n' };
    let total = if nops == 0 { 1 } else { nops };
    let mut rc = 0;
    for i in 0..total {
        let operand: &[u8] = if nops == 0 { b"user" } else { ops[i] };
        if operand != b"user" {
            puts(out, "id: '");
            putb(out, operand);
            puts(out, "': no such user\n");
            rc = 1;
            continue;
        }
        match mode {
            0 => puts(out, "uid=1000(user) gid=1000(user) groups=1000(user)\n"),
            1 | 2 | 3 => {
                if name {
                    puts(out, "user");
                } else {
                    puts(out, "1000");
                }
                putc(out, delim);
            }
            _ => {}
        }
    }
    rc
}

/// Split an absolute path into component slices on '/'.
fn rp_components<'a>(path: &'a [u8], comps: &mut [&'a [u8]; 64]) -> usize {
    let mut n = 0usize;
    let mut i = 0usize;
    while i < path.len() {
        while i < path.len() && path[i] == b'/' { i += 1; }
        let s = i;
        while i < path.len() && path[i] != b'/' { i += 1; }
        if i > s && n < comps.len() {
            comps[n] = &path[s..i];
            n += 1;
        }
    }
    n
}

/// Compute a lexical relative path from absolute `base` to `target`
/// (gnulib relpath semantics: "." for equal paths, ".." components for
/// ancestors of the target).
fn rp_relative(base: &[u8], target: &[u8], out: &mut [u8]) -> Option<usize> {
    let mut bc = [b"" as &[u8]; 64];
    let mut tc = [b"" as &[u8]; 64];
    let bn = rp_components(base, &mut bc);
    let tn = rp_components(target, &mut tc);
    let mut common = 0usize;
    while common < bn && common < tn && bc[common] == tc[common] {
        common += 1;
    }
    let mut n = 0usize;
    let mut first = true;
    let mut put = |part: &[u8]| -> bool {
        if !first {
            if n >= out.len() { return false; }
            out[n] = b'/';
            n += 1;
        }
        if n + part.len() > out.len() { return false; }
        out[n..n + part.len()].copy_from_slice(part);
        n += part.len();
        first = false;
        true
    };
    for _ in common..bn {
        if !put(b"..") { return None; }
    }
    for idx in common..tn {
        if !put(tc[idx]) { return None; }
    }
    if n == 0 {
        if out.is_empty() { return None; }
        out[0] = b'.';
        n = 1;
    }
    Some(n)
}

const RP_ENOENT: u8 = 0;
const RP_ENOTDIR: u8 = 1;

fn rp_errmsg(kind: u8) -> &'static str {
    if kind == RP_ENOTDIR { "Not a directory" } else { "No such file or directory" }
}

fn rp_error(out: &mut dyn Sink, prog: &str, arg: &[u8], kind: u8, quiet: bool) {
    if quiet { return; }
    puts(out, prog);
    puts(out, ": ");
    if arg.is_empty() {
        puts(out, "''");
    } else {
        putb(out, arg);
    }
    puts(out, ": ");
    puts(out, rp_errmsg(kind));
    puts(out, "\n");
}

/// Canonicalise `arg` into `dst` the way gnulib
/// canonicalize_filename_mode() does for a filesystem without symlinks:
/// `mode` 0 = default (every component but the last must exist),
/// 1 = -e (all components must exist), 2 = -m (nothing needs to exist).
/// A path that walks through a non-directory (including a trailing slash,
/// `.` or `..` after a plain file) fails with `Not a directory`; a missing
/// component that had to exist fails with `No such file or directory`.
fn rp_canon(shell: &Shell, arg: &[u8], mode: u8, dst: &mut [u8]) -> Result<usize, u8> {
    if arg.is_empty() {
        return Err(RP_ENOENT);
    }
    /* `~` and `~/...` expand to HOME for consistency with the other path
     * commands of this shell (GNU realpath itself does not expand it, the
     * invoking shell does). */
    let mut home_buf = [0u8; PATH_MAX];
    let mut home_len = 0usize;
    let mut body = arg;
    if arg[0] == b'~' && (arg.len() == 1 || arg[1] == b'/') {
        let home = shell.get_var(b"HOME").unwrap_or(b"/");
        let h = if home.is_empty() { b"/" as &[u8] } else { home };
        if h.len() >= home_buf.len() {
            return Err(RP_ENOENT);
        }
        home_buf[..h.len()].copy_from_slice(h);
        home_len = h.len();
        body = &arg[1..];
    }
    let mut raw = [0u8; PATH_MAX];
    let mut rn: usize;
    if body.first() == Some(&b'/') {
        if body.len() >= raw.len() {
            return Err(RP_ENOENT);
        }
        raw[..body.len()].copy_from_slice(body);
        rn = body.len();
    } else {
        let base: &[u8] = if home_len > 0 { &home_buf[..home_len] } else { &shell.cwd[..shell.cwd_len] };
        if base.len() + 1 + body.len() >= raw.len() {
            return Err(RP_ENOENT);
        }
        raw[..base.len()].copy_from_slice(base);
        rn = base.len();
        if !body.is_empty() {
            if rn == 0 || raw[rn - 1] != b'/' {
                raw[rn] = b'/';
                rn += 1;
            }
            raw[rn..rn + body.len()].copy_from_slice(body);
            rn += body.len();
        }
    }
    if rn == 0 {
        return Err(RP_ENOENT);
    }
    let trailing = raw[rn - 1] == b'/';
    let mut outn = 1usize;
    dst[0] = b'/';
    let mut i = 0usize;
    while i < rn {
        while i < rn && raw[i] == b'/' { i += 1; }
        let s = i;
        while i < rn && raw[i] != b'/' { i += 1; }
        if i == s { break; }
        let comp = &raw[s..i];
        let mut j = i;
        while j < rn && raw[j] == b'/' { j += 1; }
        let more = j < rn;
        if comp == b"." || comp == b".." {
            if mode != 2 && outn > 1 {
                match fs::stat(to_str(&dst[..outn])) {
                    Some(st) if st.mode == fs::MODE_DIR => {}
                    Some(_) => return Err(RP_ENOTDIR),
                    None => return Err(RP_ENOENT),
                }
            }
            if comp == b".." {
                while outn > 1 && dst[outn - 1] != b'/' { outn -= 1; }
                if outn > 1 { outn -= 1; }
            }
            continue;
        }
        /* The directory we are about to enter must exist and be a directory
         * (unless -m). */
        if mode != 2 && outn > 1 {
            match fs::stat(to_str(&dst[..outn])) {
                Some(st) if st.mode == fs::MODE_DIR => {}
                Some(_) => return Err(RP_ENOTDIR),
                None => return Err(RP_ENOENT),
            }
        }
        if outn + 1 + comp.len() >= dst.len() {
            return Err(RP_ENOENT);
        }
        if outn > 1 { dst[outn] = b'/'; outn += 1; }
        dst[outn..outn + comp.len()].copy_from_slice(comp);
        outn += comp.len();
        if mode == 2 {
            continue;
        }
        match fs::stat(to_str(&dst[..outn])) {
            Some(st) => {
                if more && st.mode != fs::MODE_DIR {
                    return Err(RP_ENOTDIR);
                }
            }
            None => {
                if more || mode == 1 {
                    return Err(RP_ENOENT);
                }
            }
        }
    }
    if trailing && mode != 2 && outn > 1 {
        match fs::stat(to_str(&dst[..outn])) {
            Some(st) if st.mode == fs::MODE_DIR => {}
            Some(_) => return Err(RP_ENOTDIR),
            None => return Err(RP_ENOENT),
        }
    }
    Ok(outn)
}

/// GNU realpath `path_prefix()`: is canonical `prefix` a parent of (or equal
/// to) canonical `path`?  Both are absolute.
fn rp_prefix(prefix: &[u8], path: &[u8]) -> bool {
    if prefix.len() == 1 {
        return path.len() >= 1 && path[0] == b'/' && (path.len() == 1 || path.get(1) != Some(&b'/'));
    }
    if path.len() < prefix.len() || &path[..prefix.len()] != prefix {
        return false;
    }
    path.len() == prefix.len() || path[prefix.len()] == b'/'
}

/// Resolve one `--long[=value]` argument per GNU getopt_long rules: exact
/// name first, then unique prefix; aliases sharing an id are not ambiguous.
/// Diagnostics are written to `out`; `Err` means the command must exit 1.
fn rp_parse_long<'a>(
    prog: &str,
    args: &[&'a [u8]],
    k: usize,
    table: &[(&str, bool, u8)],
    out: &mut dyn Sink,
) -> Result<(u8, Option<&'a [u8]>, usize), ()> {
    let a = args[k];
    let body = &a[2..];
    let mut eq: Option<usize> = None;
    let mut i = 0usize;
    while i < body.len() {
        if body[i] == b'=' { eq = Some(i); break; }
        i += 1;
    }
    let name = &body[..eq.unwrap_or(body.len())];
    let val: Option<&'a [u8]> = eq.map(|e| &body[e + 1..]);
    let mut hit: Option<usize> = None;
    for (ti, (nm, _, _)) in table.iter().enumerate() {
        if nm.as_bytes() == name { hit = Some(ti); break; }
    }
    if hit.is_none() {
        let mut first: Option<usize> = None;
        let mut count = 0usize;
        let mut same = true;
        let mut first_id = 0u8;
        for (ti, (nm, _, id)) in table.iter().enumerate() {
            if nm.as_bytes().starts_with(name) {
                if count == 0 { first = Some(ti); first_id = *id; }
                else if *id != first_id { same = false; }
                count += 1;
            }
        }
        if count == 0 {
            puts(out, prog);
            puts(out, ": unrecognized option '");
            putb(out, a);
            puts(out, "'\nTry '");
            puts(out, prog);
            puts(out, " --help' for more information.\n");
            return Err(());
        }
        if same {
            hit = first;
        } else {
            puts(out, prog);
            puts(out, ": option '");
            putb(out, a);
            puts(out, "' is ambiguous; possibilities:");
            for (nm, _, _) in table.iter() {
                if nm.as_bytes().starts_with(name) {
                    puts(out, " '--");
                    puts(out, nm);
                    puts(out, "'");
                }
            }
            puts(out, "\nTry '");
            puts(out, prog);
            puts(out, " --help' for more information.\n");
            return Err(());
        }
    }
    let (nm, req, id) = table[hit.unwrap()];
    if val.is_some() && !req {
        puts(out, prog);
        puts(out, ": option '--");
        puts(out, nm);
        puts(out, "' doesn't allow an argument\nTry '");
        puts(out, prog);
        puts(out, " --help' for more information.\n");
        return Err(());
    }
    if req {
        if let Some(v) = val {
            return Ok((id, Some(v), 1));
        }
        if k + 1 >= args.len() {
            puts(out, prog);
            puts(out, ": option '--");
            puts(out, nm);
            puts(out, "' requires an argument\nTry '");
            puts(out, prog);
            puts(out, " --help' for more information.\n");
            return Err(());
        }
        return Ok((id, Some(args[k + 1]), 2));
    }
    Ok((id, None, 1))
}

/// GNU coreutils 8.32 `realpath --help` (argv0 = realpath).
const REALPATH_HELP: &[u8] = r#"Usage: realpath [OPTION]... FILE...
Print the resolved absolute file name;
all but the last component must exist

  -e, --canonicalize-existing  all components of the path must exist
  -m, --canonicalize-missing   no path components need exist or be a directory
  -L, --logical                resolve '..' components before symlinks
  -P, --physical               resolve symlinks as encountered (default)
  -q, --quiet                  suppress most error messages
      --relative-to=DIR        print the resolved path relative to DIR
      --relative-base=DIR      print absolute paths unless paths below DIR
  -s, --strip, --no-symlinks   don't expand symlinks
  -z, --zero                   end each output line with NUL, not newline

      --help     display this help and exit
      --version  output version information and exit

GNU coreutils online help: <https://www.gnu.org/software/coreutils/>
Report any translation bugs to <https://translationproject.org/team/>
Full documentation <https://www.gnu.org/software/coreutils/realpath>
or available locally via: info '(coreutils) realpath invocation'
"#.as_bytes();

/// GNU coreutils 8.32 `readlink --help` (argv0 = readlink).
const READLINK_HELP: &[u8] = r#"Usage: readlink [OPTION]... FILE...
Print value of a symbolic link or canonical file name

  -f, --canonicalize            canonicalize by following every symlink in
                                every component of the given name recursively;
                                all but the last component must exist
  -e, --canonicalize-existing   canonicalize by following every symlink in
                                every component of the given name recursively,
                                all components must exist
  -m, --canonicalize-missing    canonicalize by following every symlink in
                                every component of the given name recursively,
                                without requirements on components existence
  -n, --no-newline              do not output the trailing delimiter
  -q, --quiet
  -s, --silent                  suppress most error messages (on by default)
  -v, --verbose                 report error messages
  -z, --zero                    end each output line with NUL, not newline
      --help     display this help and exit
      --version  output version information and exit

GNU coreutils online help: <https://www.gnu.org/software/coreutils/>
Report any translation bugs to <https://translationproject.org/team/>
Full documentation <https://www.gnu.org/software/coreutils/readlink>
or available locally via: info '(coreutils) readlink invocation'
"#.as_bytes();

/// Options of GNU realpath 8.32 in longopts order: (name, takes_arg, id).
const RP_LONG_OPTS: &[(&str, bool, u8)] = &[
    ("canonicalize-existing", false, 1),
    ("canonicalize-missing", false, 2),
    ("relative-to", true, 3),
    ("relative-base", true, 4),
    ("quiet", false, 5),
    ("strip", false, 6),
    ("no-symlinks", false, 6),
    ("zero", false, 7),
    ("logical", false, 8),
    ("physical", false, 9),
    ("help", false, 10),
    ("version", false, 11),
];

/// `realpath [-e|-m] [-L|-P|-s] [--relative-to=DIR] [--relative-base=DIR]
/// [-q] [-z] [--] FILE...` aligned with GNU coreutils 8.32.
fn cmd_realpath(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let args: &[&[u8]] = &cmd.argv[..cmd.argc];
    let mut mode = 0u8;
    let mut quiet = false;
    let mut zero = false;
    let mut rel_to: Option<&[u8]> = None;
    let mut rel_base: Option<&[u8]> = None;
    let mut paths: [&[u8]; MAX_ARGS] = [&[]; MAX_ARGS];
    let mut pc = 0usize;
    let mut k = 1usize;
    while k < args.len() {
        let a = args[k];
        if a == b"--" {
            k += 1;
            while k < args.len() {
                if pc < MAX_ARGS { paths[pc] = args[k]; pc += 1; }
                k += 1;
            }
            break;
        }
        if a.len() > 2 && a[0] == b'-' && a[1] == b'-' {
            match rp_parse_long("realpath", args, k, RP_LONG_OPTS, out) {
                Err(()) => return 1,
                Ok((id, val, used)) => {
                    k += used;
                    match id {
                        1 => mode = 1,
                        2 => mode = 2,
                        3 => rel_to = val,
                        4 => rel_base = val,
                        5 => quiet = true,
                        6 => {} /* --strip/--no-symlinks: nothing to expand */
                        7 => zero = true,
                        8 => {} /* --logical: no symlinks, same as physical */
                        9 => {} /* --physical: default */
                        10 => { out.write(REALPATH_HELP); return 0; }
                        _ => { puts(out, "realpath (Novus OS nsh) 1.0\n"); return 0; }
                    }
                }
            }
            continue;
        }
        if a.len() > 1 && a[0] == b'-' {
            for &f in &a[1..] {
                match f {
                    b'e' => mode = 1,
                    b'm' => mode = 2,
                    b'L' | b'P' => {} /* logical/physical: no symlinks in NovusFS */
                    b's' => {} /* -s/--strip: do not expand symlinks (not -q!) */
                    b'q' => quiet = true,
                    b'z' => zero = true,
                    _ => {
                        puts(out, "realpath: invalid option -- '");
                        putc(out, f);
                        puts(out, "'\nTry 'realpath --help' for more information.\n");
                        return 1;
                    }
                }
            }
            k += 1;
            continue;
        }
        if pc < MAX_ARGS { paths[pc] = a; pc += 1; }
        k += 1;
    }
    if pc == 0 {
        puts(out, "realpath: missing operand\nTry 'realpath --help' for more information.\n");
        return 1;
    }
    /* GNU: --relative-base without --relative-to becomes both; a base that
     * is not a prefix of --relative-to disables relative output entirely. */
    let base_is_to = rel_base.is_some() && rel_to.is_none();
    let rel_to_eff: Option<&[u8]> = if rel_to.is_some() { rel_to } else { rel_base };
    let mut to_buf = [0u8; PATH_MAX];
    let mut to_len = 0usize;
    let mut have_to = false;
    let mut base_buf = [0u8; PATH_MAX];
    let mut base_len = 0usize;
    let mut have_base = false;
    if let Some(rt) = rel_to_eff {
        match rp_canon(shell, rt, mode, &mut to_buf) {
            Ok(n) => {
                if mode == 1 {
                    match fs::stat(to_str(&to_buf[..n])) {
                        Some(st) if st.mode == fs::MODE_DIR => {}
                        Some(_) => {
                            rp_error(out, "realpath", rt, RP_ENOTDIR, false);
                            return 1;
                        }
                        None => {
                            rp_error(out, "realpath", rt, RP_ENOENT, false);
                            return 1;
                        }
                    }
                }
                to_len = n;
                have_to = true;
            }
            Err(kind) => {
                rp_error(out, "realpath", rt, kind, false);
                return 1;
            }
        }
    }
    if base_is_to {
        if have_to {
            base_buf[..to_len].copy_from_slice(&to_buf[..to_len]);
            base_len = to_len;
            have_base = true;
        }
    } else if let Some(rb) = rel_base {
        match rp_canon(shell, rb, mode, &mut base_buf) {
            Ok(n) => {
                if mode == 1 {
                    match fs::stat(to_str(&base_buf[..n])) {
                        Some(st) if st.mode == fs::MODE_DIR => {}
                        Some(_) => {
                            rp_error(out, "realpath", rb, RP_ENOTDIR, false);
                            return 1;
                        }
                        None => {
                            rp_error(out, "realpath", rb, RP_ENOENT, false);
                            return 1;
                        }
                    }
                }
                if have_to && rp_prefix(&base_buf[..n], &to_buf[..to_len]) {
                    base_len = n;
                    have_base = true;
                } else {
                    /* relative-to is a no-op without relative-base in front */
                    have_to = false;
                    have_base = false;
                }
            }
            Err(kind) => {
                rp_error(out, "realpath", rb, kind, false);
                return 1;
            }
        }
    }
    let mut status = 0;
    for pi in 0..pc {
        let arg = paths[pi];
        let mut abs = [0u8; PATH_MAX];
        let n = match rp_canon(shell, arg, mode, &mut abs) {
            Ok(n) => n,
            Err(kind) => {
                rp_error(out, "realpath", arg, kind, quiet);
                status = 1;
                continue;
            }
        };
        let mut result = [0u8; PATH_MAX];
        let mut rel_n: Option<usize> = None;
        if have_to && (!have_base || rp_prefix(&base_buf[..base_len], &abs[..n])) {
            if let Some(rn) = rp_relative(&to_buf[..to_len], &abs[..n], &mut result) {
                rel_n = Some(rn);
            }
        }
        match rel_n {
            Some(rn) => putb(out, &result[..rn]),
            None => putb(out, &abs[..n]),
        }
        putc(out, if zero { 0 } else { b'\n' });
    }
    status
}

/// Options of GNU readlink 8.32 in longopts order: (name, takes_arg, id).
const RL_LONG_OPTS: &[(&str, bool, u8)] = &[
    ("canonicalize", false, 1),
    ("canonicalize-existing", false, 2),
    ("canonicalize-missing", false, 3),
    ("no-newline", false, 4),
    ("quiet", false, 5),
    ("silent", false, 6),
    ("verbose", false, 7),
    ("zero", false, 8),
    ("help", false, 9),
    ("version", false, 10),
];

/// `readlink [-f|-e|-m] [-n] [-q|-s|-v] [-z] FILE...`.  Plain readlink reads
/// the target of a real symbolic link through SYS_READLINK; a non-symlink is
/// EINVAL and a missing path ENOENT, matching GNU. Canonicalising modes still
/// use the path canonicaliser below.
fn cmd_readlink(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let args: &[&[u8]] = &cmd.argv[..cmd.argc];
    let mut canon: Option<u8> = None;
    let mut no_nl = false;
    let mut quiet = false;
    let mut verbose = false;
    let mut zero = false;
    let mut paths: [&[u8]; MAX_ARGS] = [&[]; MAX_ARGS];
    let mut pc = 0usize;
    let mut k = 1usize;
    while k < args.len() {
        let a = args[k];
        if a == b"--" {
            k += 1;
            while k < args.len() {
                if pc < MAX_ARGS { paths[pc] = args[k]; pc += 1; }
                k += 1;
            }
            break;
        }
        if a.len() > 2 && a[0] == b'-' && a[1] == b'-' {
            match rp_parse_long("readlink", args, k, RL_LONG_OPTS, out) {
                Err(()) => return 1,
                Ok((id, _, used)) => {
                    k += used;
                    match id {
                        1 => canon = Some(0),
                        2 => canon = Some(1),
                        3 => canon = Some(2),
                        4 => no_nl = true,
                        5 | 6 => { quiet = true; verbose = false; }
                        7 => { verbose = true; quiet = false; }
                        8 => zero = true,
                        9 => { out.write(READLINK_HELP); return 0; }
                        _ => { puts(out, "readlink (Novus OS nsh) 1.0\n"); return 0; }
                    }
                }
            }
            continue;
        }
        if a.len() > 1 && a[0] == b'-' {
            for &f in &a[1..] {
                match f {
                    b'f' => canon = Some(0),
                    b'e' => canon = Some(1),
                    b'm' => canon = Some(2),
                    b'n' => no_nl = true,
                    b'q' | b's' => { quiet = true; verbose = false; }
                    b'v' => { verbose = true; quiet = false; }
                    b'z' => zero = true,
                    _ => {
                        puts(out, "readlink: invalid option -- '");
                        putc(out, f);
                        puts(out, "'\nTry 'readlink --help' for more information.\n");
                        return 1;
                    }
                }
            }
            k += 1;
            continue;
        }
        if pc < MAX_ARGS { paths[pc] = a; pc += 1; }
        k += 1;
    }
    if pc == 0 {
        puts(out, "readlink: missing operand\nTry 'readlink --help' for more information.\n");
        return 1;
    }
    if pc > 1 {
        if no_nl {
            puts(out, "readlink: ignoring --no-newline with multiple arguments\n");
            no_nl = false;
        }
    }
    let mut status = 0;
    for pi in 0..pc {
        let arg = paths[pi];
        let mut abs = [0u8; PATH_MAX];
        match canon {
            None => {
                /* Plain readlink: read the link's stored target directly. A
                 * non-symlink that exists is EINVAL, a missing path is ENOENT. */
                let mut abs2 = [0u8; PATH_MAX];
                let an = shell.abs_path(arg, &mut abs2);
                let rc = fs::readlink(to_str(&abs2[..an]), &mut abs);
                if rc >= 0 {
                    putb(out, &abs[..rc as usize]);
                    if !no_nl {
                        putc(out, if zero { 0 } else { b'\n' });
                    }
                } else {
                    status = 1;
                    if verbose && !quiet {
                        puts(out, "readlink: ");
                        putb(out, arg);
                        puts(out, ": ");
                        if rc == sys::SVC_EINVAL {
                            puts(out, "Invalid argument\n");
                        } else if rc == sys::SVC_ENOENT {
                            puts(out, "No such file or directory\n");
                        } else if rc == sys::SVC_ENOTSUP {
                            puts(out, "Operation not supported\n");
                        } else {
                            puts(out, sys::svc_error_name(rc));
                            putc(out, b'\n');
                        }
                    }
                }
            }
            Some(mode) => match rp_canon(shell, arg, mode, &mut abs) {
                Err(kind) => {
                    status = 1;
                    if verbose && !quiet {
                        rp_error(out, "readlink", arg, kind, false);
                    }
                }
                Ok(n) => {
                    putb(out, &abs[..n]);
                    if !no_nl {
                        putc(out, if zero { 0 } else { b'\n' });
                    }
                }
            },
        }
    }
    status
}

fn cmd_which(_shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    /* Exit 1 when anything asked for was not found, as `which` does: a
     * script testing `which foo && run` used to take the "not found" line as
     * success because the status was always 0. */
    let mut status = 0;
    let mut k = 1usize;
    let mut opts_done = false;
    while k < cmd.argc {
        let a = cmd.argv[k];
        if !opts_done && a == b"--" {
            opts_done = true;
            k += 1;
            continue;
        }
        if !opts_done && a == b"-a" {
            k += 1;
            continue;
        }
        if !opts_done && a.len() > 1 && a[0] == b'-' && a != b"-" {
            puts(out, "which: illegal option -- ");
            putc(out, a[1]);
            puts(out, "\nwhich: usage: which [-a] args\n");
            return 2;
        }
        break;
    }
    if k >= cmd.argc {
        return 1;
    }
    for i in k..cmd.argc {
        let name = cmd.argv[i];
        if is_builtin(name) {
            putb(out, name);
            puts(out, " is a shell builtin\n");
        } else if KNOWN_APPS.iter().any(|a| a.as_bytes() == name) {
            /* The kernel seeds every built-in to /Novus/bin as a NUC file on a
             * writable root and runs that copy; on a read-only root the same
             * image runs from the kernel blob. This used to answer "/bin/",
             * a directory that does not exist anywhere in the tree. */
            putb(out, name);
            puts(out, " is ");
            puts(out, SYSAPP_DIR);
            putc(out, b'/');
            putb(out, name);
            puts(out, SYSAPP_EXT);
            putc(out, b'\n');
        } else {
            putb(out, name);
            puts(out, ": not found\n");
            status = 1;
        }
    }
    status
}

/// `type [-a] [-t] [-p] name...`: say how each name would be interpreted.
/// nsh had no `type` at all (status 127, "type: command not found"), so a
/// script asking whether something is a builtin had to scrape `which`
/// output. The three kinds are the ones `which` knows: aliases, shell
/// builtins and the bundled applications under `/Novus/bin`.
///
/// * default: `name is a shell builtin`, `name is aliased to 'value'` or
///   `name is /Novus/bin/name.nuc`;
/// * `-t`: just the word `alias`, `builtin` or `file`;
/// * `-a`: every match instead of only the first (a name may be both an
///   alias and a builtin);
/// * `-p`: only the application path (`/Novus/bin/name.nuc`), nothing for a
///   builtin or alias, as bash does;
/// * unknown names print `type: name: not found` and leave status 1; an
///   unknown option is status 2 with the usage line.
fn cmd_type(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut want_t = false;
    let mut want_a = false;
    let mut want_p = false;
    let mut k = 1usize;
    while k < cmd.argc {
        let a = cmd.argv[k];
        if a == b"--" {
            k += 1;
            break;
        }
        if a.len() > 1 && a[0] == b'-' && a != b"-" {
            if a.len() > 2 && a[1] == b'-' {
                puts(out, "type: --: invalid option\n");
                puts(out, "type: usage: type [-afptP] name [name ...]\n");
                return 2;
            }
            let mut ok = true;
            let mut bad = 0u8;
            for &f in &a[1..] {
                match f {
                    b't' => want_t = true,
                    b'a' => want_a = true,
                    b'p' => want_p = true,
                    b'P' => want_p = true,
                    b'f' => {}
                    _ => {
                        ok = false;
                        bad = f;
                        break;
                    }
                }
            }
            if !ok {
                puts(out, "type: -");
                putc(out, bad);
                puts(out, ": invalid option\n");
                puts(out, "type: usage: type [-afptP] name [name ...]\n");
                return 2;
            }
            k += 1;
            continue;
        }
        break;
    }
    let mut status = 0;
    for i in k..cmd.argc {
        let name = cmd.argv[i];
        let mut found = false;
        let mut stop = false;
        let mut aval = [0u8; 64];
        let mut avlen = 0usize;
        if let Some(v) = shell.get_alias(name) {
            avlen = v.len().min(64);
            aval[..avlen].copy_from_slice(&v[..avlen]);
        }
        if avlen > 0 {
            found = true;
            if want_t {
                puts(out, "alias\n");
            } else if !want_p {
                putb(out, name);
                puts(out, " is aliased to '");
                putb(out, &aval[..avlen]);
                puts(out, "'\n");
            }
            if !want_a {
                stop = true;
            }
        }
        if !stop && is_builtin(name) {
            found = true;
            if want_t {
                puts(out, "builtin\n");
            } else if !want_p {
                putb(out, name);
                puts(out, " is a shell builtin\n");
            }
            if !want_a {
                stop = true;
            }
        }
        if !stop && KNOWN_APPS.iter().any(|a| a.as_bytes() == name) {
            found = true;
            if want_t {
                puts(out, "file\n");
            } else if want_p {
                puts(out, SYSAPP_DIR);
                putc(out, b'/');
                putb(out, name);
                puts(out, SYSAPP_EXT);
                putc(out, b'\n');
            } else {
                putb(out, name);
                puts(out, " is ");
                puts(out, SYSAPP_DIR);
                putc(out, b'/');
                putb(out, name);
                puts(out, SYSAPP_EXT);
                putc(out, b'\n');
            }
        }
        if !found {
            if !want_t && !want_p {
                puts(out, "type: ");
                putb(out, name);
                puts(out, ": not found\n");
            }
            status = 1;
        }
    }
    status
}

/// `command [-p] [-v|-V] name [args...]`: run `name` without alias
/// expansion, or say how the shell would look it up. nsh had no `command`
/// builtin at all (status 127), so `command -v x`, `command -V x` and
/// `command ls` (to get past `alias ls='ls -l'`) all failed with
/// "command: command not found".
///
/// * `-v`: `name` for a builtin, `alias name='value'` for an alias,
///   `/Novus/bin/name.nuc` for a bundled application, nothing and status 1
///   when unknown;
/// * `-V`: the verbose form (`name is a shell builtin`, `name is aliased to
///   'value'`, `name is /Novus/bin/name.nuc`, `command: name: not found`);
/// * `-p`: accepted and ignored (there is one fixed search path);
/// * otherwise the command runs with the alias table bypassed, builtins and
///   applications alike, and its status is passed through (127 = not found).
fn cmd_command(shell: &mut Shell, cmd: &Cmd, stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut want_v = false;
    let mut want_big_v = false;
    let mut k = 1usize;
    while k < cmd.argc {
        let a = cmd.argv[k];
        if a == b"--" {
            k += 1;
            break;
        }
        if a.len() > 1 && a[0] == b'-' && a != b"-" {
            let mut ok = true;
            let mut bad = 0u8;
            for &f in &a[1..] {
                match f {
                    b'p' => {}
                    b'v' => want_v = true,
                    b'V' => want_big_v = true,
                    _ => {
                        /* Keep the first offending byte: for `--bad` that is
                         * the second dash, so the diagnostic names `--`
                         * rather than the last letter of the long token. */
                        if ok {
                            ok = false;
                            bad = f;
                        }
                    }
                }
            }
            if !ok {
                puts(out, "command: -");
                putc(out, bad);
                puts(out, ": invalid option\n");
                puts(out, "command: usage: command [-pVv] command [arg ...]\n");
                return 2;
            }
            k += 1;
            continue;
        }
        break;
    }
    if want_v || want_big_v {
        let mut status = 0;
        for i in k..cmd.argc {
            let name = cmd.argv[i];
            let mut aval = [0u8; 64];
            let mut avlen = 0usize;
            if let Some(v) = shell.get_alias(name) {
                avlen = v.len().min(64);
                aval[..avlen].copy_from_slice(&v[..avlen]);
            }
            if avlen > 0 {
                if want_v {
                    puts(out, "alias ");
                    putb(out, name);
                    putc(out, b'=');
                    alias_put_quoted(out, &aval[..avlen]);
                    putc(out, b'\n');
                } else {
                    putb(out, name);
                    puts(out, " is aliased to '");
                    putb(out, &aval[..avlen]);
                    puts(out, "'\n");
                }
            } else if is_builtin(name) {
                if want_v {
                    putb(out, name);
                    putc(out, b'\n');
                } else {
                    putb(out, name);
                    puts(out, " is a shell builtin\n");
                }
            } else if KNOWN_APPS.iter().any(|a| a.as_bytes() == name) {
                if want_v {
                    puts(out, SYSAPP_DIR);
                    putc(out, b'/');
                    putb(out, name);
                    puts(out, SYSAPP_EXT);
                    putc(out, b'\n');
                } else {
                    putb(out, name);
                    puts(out, " is ");
                    puts(out, SYSAPP_DIR);
                    putc(out, b'/');
                    putb(out, name);
                    puts(out, SYSAPP_EXT);
                    putc(out, b'\n');
                }
            } else {
                if want_big_v {
                    puts(out, "command: ");
                    putb(out, name);
                    puts(out, ": not found\n");
                }
                status = 1;
            }
        }
        return status;
    }
    if k >= cmd.argc {
        return 0;
    }
    let mut sub = Cmd::new();
    sub.argc = cmd.argc - k;
    for i in 0..sub.argc {
        sub.argv[i] = cmd.argv[k + i];
    }
    sub.redir_in = cmd.redir_in;
    sub.redir_out = cmd.redir_out;
    sub.append = cmd.append;
    sub.too_long = cmd.too_long;
    sub.bad_fd = cmd.bad_fd;
    run_direct(shell, &sub, stdin, out)
}

const BUILTIN_USAGE: &str = "builtin: usage: builtin [shell-builtin [arg ...]]\n";
const BUILTIN_HELP: &[u8] = b"Usage: builtin [shell-builtin [arg ...]]\nExecute shell builtins.\n\nRun the shell builtin NAME with ARGUMENTS without alias lookup or\nexternal command resolution.\n";

/// `builtin [name [args...]]`: run a shell builtin directly, bypassing the
/// alias table and external commands. With no arguments it succeeds quietly.
fn cmd_builtin(shell: &mut Shell, cmd: &Cmd, stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut k = 1usize;
    while k < cmd.argc {
        let a = cmd.argv[k];
        if a == b"--" {
            k += 1;
            break;
        }
        if a == b"--help" {
            out.write(BUILTIN_HELP);
            return 2;
        }
        if a.len() > 1 && a[0] == b'-' && a != b"-" {
            if a.len() > 2 && a[1] == b'-' {
                puts(out, "builtin: --: invalid option\n");
            } else {
                puts(out, "builtin: -");
                putc(out, a[1]);
                puts(out, ": invalid option\n");
            }
            out.write(BUILTIN_USAGE.as_bytes());
            return 2;
        }
        break;
    }
    if k >= cmd.argc {
        return 0;
    }
    let name = cmd.argv[k];
    let Some(f) = lookup_builtin(name) else {
        puts(out, "builtin: ");
        putb(out, name);
        puts(out, ": not a shell builtin\n");
        return 1;
    };
    let mut sub = Cmd::new();
    sub.argc = cmd.argc - k;
    for i in 0..sub.argc {
        sub.argv[i] = cmd.argv[k + i];
    }
    sub.redir_in = cmd.redir_in;
    sub.redir_out = cmd.redir_out;
    sub.append = cmd.append;
    sub.too_long = cmd.too_long;
    sub.bad_fd = cmd.bad_fd;
    sub.subst_status = cmd.subst_status;
    f(shell, &sub, stdin, out)
}

const TOUCH_HELP: &[u8] = br#"Usage: touch [OPTION]... FILE...
Create each FILE empty when it does not exist.

NovusFS has no utime operation, so timestamp-changing options are
recognized but rejected with an error instead of silently doing nothing.
  -c, --no-create        do not create any files
  -h, --no-dereference   accepted for compatibility (no symbolic links)
  -a, -m, -d, -t, -r, --time, --date, --reference
                         recognized but setting timestamps is unsupported
      --help     display this help and exit
      --version  output version information and exit

Full documentation <https://www.gnu.org/software/coreutils/touch>
or available locally via: info '(coreutils) touch invocation'
"#;

fn cmd_touch(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    /* Nothing here was parsed as an option: every argument was a path, so
     * `touch -c /w/x` created a file literally named "-c" in the current
     * directory and then touched the real path, and `touch -q /w/x` did the
     * same instead of refusing a switch it cannot honour. Only -c/--no-create
     * is implemented: the VFS has no utime, so -a/-m/-d/-t/-r would be
     * accepted and then change nothing - refused instead of lying. */
    let mut no_create = false;
    let mut bad_time = false;
    let mut paths: [&[u8]; MAX_ARGS] = [&[]; MAX_ARGS];
    let mut pc = 0usize;
    let mut opts_done = false;
    let opts_tbl: [&[u8]; 7] = [
        b"time", b"no-create", b"date", b"reference", b"no-dereference",
        b"help", b"version",
    ];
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
            let eq_at = body.iter().position(|&c| c == b'=');
            let key: &[u8] = match eq_at { Some(q) => &body[..q], None => body };
            let val_part: Option<&[u8]> = match eq_at { Some(q) => Some(&body[q + 1..]), None => None };
            let (idx, count) = long_resolve_table(key, &opts_tbl);
            if count == 0 {
                puts(out, "touch: unrecognized option '");
                out.write(a);
                puts(out, "'\nTry 'touch --help' for more information.\n");
                return 1;
            }
            if count > 1 {
                long_ambig_msg("touch", a, key, &opts_tbl, out);
                return 1;
            }
            let name = opts_tbl[idx];
            let need_arg = name == b"time" || name == b"date" || name == b"reference";
            if eq_at.is_some() && !need_arg {
                puts(out, "touch: option '--");
                putb(out, name);
                puts(out, "' doesn't allow an argument\nTry 'touch --help' for more information.\n");
                return 1;
            }
            if name == b"help" {
                out.write(TOUCH_HELP);
                return 0;
            }
            if name == b"version" {
                puts(out, "touch (Novus OS nsh) 1.0\n");
                return 0;
            }
            if name == b"no-create" {
                no_create = true;
            } else if name == b"no-dereference" {
                /* no symlinks in NovusFS */
            } else if need_arg {
                if val_part.is_none() {
                    if i + 1 < cmd.argc {
                        i += 1;
                    } else {
                        puts(out, "touch: option '--");
                        putb(out, name);
                        puts(out, "' requires an argument\nTry 'touch --help' for more information.\n");
                        return 1;
                    }
                }
                bad_time = true;
            }
            i += 1;
            continue;
        }
        if !opts_done && a.len() > 1 && a[0] == b'-' && a != b"-" {
            for &f in &a[1..] {
                match f {
                    b'c' => no_create = true,
                    _ => {
                        puts(out, "touch: invalid option -- '");
                        putc(out, f);
                        puts(out, "'\nTry 'touch --help' for more information.\n");
                        return 1;
                    }
                }
            }
            i += 1;
            continue;
        }
        if pc < MAX_ARGS {
            paths[pc] = a;
            pc += 1;
        }
        i += 1;
    }
    /* Zero operands used to return 0 silently - same shape as the `rm` bug:
     * a script that expanded its file list to nothing believed it had
     * touched something. */
    if pc == 0 {
        puts(out, "touch: missing file operand\nTry 'touch --help' for more information.\n");
        return 1;
    }
    if bad_time {
        puts(out, "touch: setting file timestamps is not supported in nsh\n");
        return 1;
    }
    let mut status = 0;
    for pi in 0..pc {
        let a = paths[pi];
        if a.is_empty() {
            if !no_create {
                puts(out, "touch: cannot touch '': No such file or directory\n");
                status = 1;
            }
            continue;
        }
        let mut abs = [0u8; PATH_MAX];
        let n = shell.abs_path(a, &mut abs);
        let ap = to_str(&abs[..n]);
        /* Two defects lived in the one-liner that used to be here. First, an
         * existing path was opened only to prove it exists and the descriptor
         * was never closed: the task table holds TASK_FD_MAX entries and the
         * shell never exits, so thirteen touches in a row left every later
         * redirect and even `ls` failing with "cannot open". Second, a
         * directory opened just as happily and got a success, while GNU touch
         * refuses it. Stat first: nothing to update on a file that already
         * exists, and the create path closes the descriptor it opens. */
        match fs::stat(ap) {
            /* An existing file or directory is a successful no-op: NovusFS
             * has no utime, but GNU touch still exits 0 when the path exists
             * (including `touch dir`), so refusing directories was wrong. */
            Some(_) => {}
            None => {
                if no_create {
                    continue;
                }
                match fs::openat(fs::AT_FDCWD, ap, fs::O_WRONLY | fs::O_CREAT) {
                    Ok(fd) => { fs::close(fd); }
                    Err(_) => {
                        puts(out, "touch: cannot touch '");
                        putb(out, a);
                        puts(out, "': No such file or directory\n");
                        status = 1;
                    }
                }
            }
        }
    }
    status
}

/* Word counting has to survive chunk boundaries: files are read one 4 KiB
 * block at a time, so `in_word` must carry over or every block boundary
 * would invent one extra word. */
#[derive(Default)]
struct WcCount {
    lines: u64,
    words: u64,
    chars: u64,
    bytes: u64,
    max_line: u64,
    cur_line: u64,
    in_word: bool,
    /* UTF-8 sequence being assembled across feed() calls: bytes still
     * expected, code point accumulated so far and the shortest value that
     * sequence may encode (rejects overlongs/surrogates/out-of-range). */
    utf8_rem: u8,
    utf8_cp: u32,
    utf8_min: u32,
}

impl WcCount {
    fn add_col(&mut self, w: u64) {
        self.cur_line += w;
    }

    fn wc_byte(&mut self, c: u8) {
        if self.utf8_rem != 0 {
            if c & 0xC0 != 0x80 {
                /* A broken sequence is not a character (GNU wc -m under
                 * UTF-8 drops it); restart at this byte. */
                self.utf8_rem = 0;
            } else {
                self.utf8_cp = (self.utf8_cp << 6) | (c & 0x3F) as u32;
                self.utf8_rem -= 1;
                if self.utf8_rem == 0 {
                    let cp = self.utf8_cp;
                    if cp >= self.utf8_min && cp <= 0x10FFFF
                        && !(0xD800..=0xDFFF).contains(&cp)
                    {
                        self.chars += 1;
                        self.add_col(wcwidth(cp));
                    }
                }
                return;
            }
        }
        match c {
            0x00..=0x7F => {
                self.chars += 1;
                if c == b'\t' {
                    /* Tabs advance to the next 8-column stop. */
                    self.cur_line = (self.cur_line / 8 + 1) * 8;
                } else if c >= 0x20 && c != 0x7F {
                    self.add_col(1);
                }
            }
            0xC2..=0xDF => {
                self.utf8_rem = 1;
                self.utf8_cp = (c & 0x1F) as u32;
                self.utf8_min = 0x80;
            }
            0xE0..=0xEF => {
                self.utf8_rem = 2;
                self.utf8_cp = (c & 0x0F) as u32;
                self.utf8_min = 0x800;
            }
            0xF0..=0xF4 => {
                self.utf8_rem = 3;
                self.utf8_cp = (c & 0x07) as u32;
                self.utf8_min = 0x10000;
            }
            /* Stray continuation or 0xF5..0xFF: invalid byte, not counted. */
            _ => {}
        }
    }

    fn feed(&mut self, b: &[u8]) {
        for &c in b.iter() {
            self.bytes += 1;
            self.wc_byte(c);
            if c == b'\n' {
                self.lines += 1;
                if self.cur_line > self.max_line {
                    self.max_line = self.cur_line;
                }
                self.cur_line = 0;
            }
            if c == b' ' || c == b'\t' || c == b'\n' || c == b'\r' {
                self.in_word = false;
            } else if !self.in_word {
                self.words += 1;
                self.in_word = true;
            }
        }
    }

    fn finish_line_width(&mut self) {
        if self.cur_line > self.max_line {
            self.max_line = self.cur_line;
        }
    }

    fn merge_total(&mut self, c: &WcCount) {
        self.lines += c.lines;
        self.words += c.words;
        self.chars += c.chars;
        self.bytes += c.bytes;
        if c.max_line > self.max_line {
            self.max_line = c.max_line;
        }
    }
}

#[derive(Clone, Copy)]
struct WcSel {
    lines: bool,
    words: bool,
    chars: bool,
    bytes: bool,
    max_line: bool,
}

fn wc_decimal_width(mut v: u64) -> usize {
    let mut w = 1usize;
    while v >= 10 {
        v /= 10;
        w += 1;
    }
    w
}

fn wc_put_padded(out: &mut dyn Sink, v: u64, width: usize) {
    let mut d = wc_decimal_width(v);
    while d < width {
        putc(out, b' ');
        d += 1;
    }
    put_dec(out, v);
}

fn wc_put_octal(out: &mut dyn Sink, b: u8) {
    out.write(&[b'\\',
        b'0' + ((b >> 6) & 7),
        b'0' + ((b >> 3) & 7),
        b'0' + (b & 7)]);
}

/// GNU coreutils quotes a file name in `wc` output only when it contains a
/// newline, using shell-escape quoting: printable runs in single quotes,
/// control/high bytes in `$'...'` with C escapes or three-digit octal.
fn wc_print_name(out: &mut dyn Sink, name: &[u8]) {
    let mut has_nl = false;
    for &b in name { if b == b'\n' { has_nl = true; break; } }
    if !has_nl { out.write(name); return; }
    let mut in_print = true;
    out.write(b"'");
    for &b in name {
        if b >= 0x20 && b <= 0x7e {
            if !in_print {
                in_print = true;
                if b == b'\'' {
                    /* close $'...', escaped quote, open a single-quoted run */
                    out.write(b"'\\''");
                    continue;
                }
                out.write(b"''");
            }
            if b == b'\'' { out.write(b"'\\''"); } else { out.write(&[b]); }
        } else {
            if in_print { out.write(b"'"); in_print = false; out.write(b"$'"); }
            match b {
                7 => out.write(b"\\a"),
                8 => out.write(b"\\b"),
                9 => out.write(b"\\t"),
                10 => out.write(b"\\n"),
                11 => out.write(b"\\v"),
                12 => out.write(b"\\f"),
                13 => out.write(b"\\r"),
                _ => wc_put_octal(out, b),
            }
        }
    }
    out.write(b"'");
}

fn print_wc_line(out: &mut dyn Sink, c: &WcCount, sel: WcSel, name: Option<&[u8]>, width: usize) {
    let mut first = true;
    if sel.lines {
        wc_put_padded(out, c.lines, width);
        first = false;
    }
    if sel.words {
        if !first {
            putc(out, b' ');
        }
        wc_put_padded(out, c.words, width);
        first = false;
    }
    if sel.chars {
        if !first {
            putc(out, b' ');
        }
        wc_put_padded(out, c.chars, width);
        first = false;
    }
    if sel.bytes {
        if !first {
            putc(out, b' ');
        }
        wc_put_padded(out, c.bytes, width);
        first = false;
    }
    if sel.max_line {
        if !first {
            putc(out, b' ');
        }
        wc_put_padded(out, c.max_line, width);
    }
    if let Some(n) = name {
        putc(out, b' ');
        wc_print_name(out, n);
    }
    putc(out, b'\n');
}

/// GNU `wc` aligns every numeric column to one width derived from the input
/// sizes: the sum of all regular file sizes seen by `stat`, rounded up to the
/// digits of that total; non-regular inputs (pipes, directories) request the
/// historical 7-column minimum. The single-file/single-column case is
/// special-cased to width 1, which is why `wc -l f` has no leading space while
/// `wc f` and `wc -l f g` do. This replaces the previous unaligned output
/// (`2 2 4 a` / `1 1 10 b` instead of GNU's column-aligned table).
fn wc_stdin_regular_size(stdin: &Stdin) -> Option<u64> {
    if !stdin.is_regular_file() {
        return None;
    }
    let fd = stdin.fd()?;
    match fs::fstat(fd) {
        Ok(st) if st.mode == fs::MODE_FILE => Some(st.size),
        _ => None,
    }
}

fn wc_number_width(shell: &Shell, cmd: &Cmd, opt_mask: u64, sel: WcSel, stdin: &Stdin) -> usize {
    let mut nfiles = 0usize;
    for k in 1..cmd.argc {
        if !arg_is_opt(opt_mask, k) {
            nfiles += 1;
        }
    }
    let implicit_stdin = nfiles == 0;
    if implicit_stdin {
        nfiles = 1;
    }
    let cols = usize::from(sel.lines)
        + usize::from(sel.words)
        + usize::from(sel.chars)
        + usize::from(sel.bytes)
        + usize::from(sel.max_line);
    if nfiles == 1 && cols == 1 {
        return 1;
    }
    let mut min_width = 1usize;
    let mut regular_total = 0u64;
    if implicit_stdin {
        if let Some(sz) = wc_stdin_regular_size(stdin) {
            regular_total = regular_total.saturating_add(sz);
        } else {
            min_width = 7;
        }
    } else {
        for k in 1..cmd.argc {
            if arg_is_opt(opt_mask, k) {
                continue;
            }
            let a = cmd.argv[k];
            if a.is_empty() {
                continue;
            }
            if a == b"-" {
                if let Some(sz) = wc_stdin_regular_size(stdin) {
                    regular_total = regular_total.saturating_add(sz);
                } else {
                    min_width = 7;
                }
                continue;
            }
            let mut abs = [0u8; PATH_MAX];
            let n = shell.abs_path(a, &mut abs);
            if n == 0 {
                continue;
            }
            let ap = to_str(&abs[..n]);
            match fs::stat(ap) {
                Some(st) if st.mode == fs::MODE_FILE => {
                    regular_total = regular_total.saturating_add(st.size);
                }
                Some(_) => min_width = 7,
                None => {}
            }
        }
    }
    let mut width = wc_decimal_width(regular_total);
    if width < min_width {
        width = min_width;
    }
    width
}

/* `wc -l` is the way everyone asks "how many lines is this", but the command
 * had no option handling at all: `-l` fell through to the file loop and came
 * back as "no such file". Accept `-l`, `-w`, `-c` and their combinations; the
 * first flag seen turns the default all-three report into a selection.
 *
 * `--` ends the options, as in every other nsh command that parses switches:
 * without it `wc -l -- log` tried to open an operand literally named "--",
 * printed "wc: --: no such file" and exited 1 after counting the real file, so
 * a correct invocation looked like a failure to any `&&` chain.
 *
 * An unknown switch used to be skipped here (`ok = false; continue;`), which
 * dropped it back into the operand loop: `wc -x log` answered
 * "wc: -x: no such file" and then counted the file anyway, so a typo looked
 * like a missing file. Refuse it the way `grep` does instead. A lone "-" is
 * not a switch: it is the operand that names standard input. */
const WC_TRY: &[u8] = b"Try 'wc --help' for more information.\n";
const WC_HELP: &[u8] = br#"Usage: wc [OPTION]... [FILE]...
  or:  wc [OPTION]... --files0-from=F
Print newline, word, and byte counts for each FILE, and a total line if
more than one FILE is specified.  A word is a non-zero-length sequence of
characters delimited by white space.

With no FILE, or when FILE is -, read standard input.

The options below may be used to select which counts are printed, always in
the following order: newline, word, character, byte, maximum line length.
  -c, --bytes            print the byte counts
  -m, --chars            print the character counts
  -l, --lines            print the newline counts
      --files0-from=F    read input from the files specified by
                           NUL-terminated names in file F;
                           If F is - then read names from standard input
  -L, --max-line-length  print the maximum display width
  -w, --words            print the word counts
      --help     display this help and exit
      --version  output version information and exit

GNU coreutils online help: <https://www.gnu.org/software/coreutils/>
Report any translation bugs to <https://translationproject.org/team/>
Full documentation <https://www.gnu.org/software/coreutils/wc>
or available locally via: info '(coreutils) wc invocation'
"#;
const WC_VERSION: &[u8] = b"wc (Novus OS nsh) 1.0\n";

/* GNU long-option table.  Every first letter in this set is unique, so all
 * common spellings such as `--l`, `--ch`, `--ma` resolve by unique prefix. */
const WC_LONG_OPTS: [(&[u8], u8); 8] = [
    (b"bytes", b'b'),
    (b"chars", b'm'),
    (b"lines", b'l'),
    (b"words", b'w'),
    (b"files0-from", b'f'),
    (b"max-line-length", b'L'),
    (b"help", b'h'),
    (b"version", b'V'),
];

fn wc_set_sel(
    sel: &mut WcSel,
    explicit: &mut bool,
    flag: u8,
) {
    if !*explicit {
        *sel = WcSel { lines: false, words: false, chars: false, bytes: false, max_line: false };
        *explicit = true;
    }
    match flag {
        b'l' => sel.lines = true,
        b'w' => sel.words = true,
        b'm' => sel.chars = true,
        b'b' | b'c' => sel.bytes = true,
        b'L' => sel.max_line = true,
        _ => {}
    }
}

fn parse_wc_flags<'a>(cmd: &Cmd<'a>, out: &mut dyn Sink) -> Result<(WcSel, u64, Option<&'a [u8]>), i32> {
    let mut sel = WcSel { lines: true, words: true, chars: false, bytes: true, max_line: false };
    let mut mask = 0u64;
    let mut explicit = false;
    let mut files0: Option<&[u8]> = None;
    let argc = cmd.argc.min(64);
    let mut k = 1usize;
    while k < argc {
        let a = cmd.argv[k];
        if a == b"--" {
            mask |= 1u64 << k;
            break;
        }
        if a.len() < 2 || a[0] != b'-' {
            k += 1;
            continue;
        }
        if a[1] == b'-' {
            let body = &a[2..];
            let (name, val) = match body.iter().position(|&c| c == b'=') {
                Some(p) => (&body[..p], Some(&body[p + 1..])),
                None => (body, None),
            };
            let mut hit: Option<(&[u8], u8)> = None;
            let mut ambiguous = 0usize;
            for &(long, flag) in WC_LONG_OPTS.iter() {
                if long == name {
                    hit = Some((long, flag));
                    ambiguous = 0;
                    break;
                }
                if long.starts_with(name) {
                    hit = Some((long, flag));
                    ambiguous += 1;
                }
            }
            let (long, flag) = match hit {
                Some(v) if ambiguous <= 1 => v,
                Some(_) => {
                    puts(out, "wc: option '");
                    putb(out, a);
                    puts(out, "' is ambiguous; possibilities:");
                    for &(cand, _) in WC_LONG_OPTS.iter() {
                        if cand.starts_with(name) {
                            puts(out, " '--");
                            putb(out, cand);
                            puts(out, "'");
                        }
                    }
                    puts(out, "\n");
                    out.write(WC_TRY);
                    return Err(1);
                }
                None => {
                    /* GNU quotes the whole offending argument, including an
                     * attached `=value`. */
                    puts(out, "wc: unrecognized option '");
                    putb(out, a);
                    puts(out, "'\n");
                    out.write(WC_TRY);
                    return Err(1);
                }
            };
            mask |= 1u64 << k;
            if flag == b'h' || flag == b'V' {
                if val.is_some() {
                    puts(out, "wc: option '--");
                    putb(out, long);
                    puts(out, "' doesn't allow an argument\n");
                    out.write(WC_TRY);
                    return Err(1);
                }
                out.write(if flag == b'h' { WC_HELP } else { WC_VERSION });
                return Err(0);
            }
            if flag == b'f' {
                let v: &'a [u8];
                if let Some(x) = val {
                    v = x;
                } else if k + 1 < cmd.argc {
                    mask |= 1u64 << (k + 1);
                    v = cmd.argv[k + 1];
                    k += 1;
                } else {
                    puts(out, "wc: option '--files0-from' requires an argument\n");
                    out.write(WC_TRY);
                    return Err(1);
                }
                files0 = Some(v);
                k += 1;
                continue;
            }
            if val.is_some() {
                puts(out, "wc: option '--");
                putb(out, long);
                puts(out, "' doesn't allow an argument\n");
                out.write(WC_TRY);
                return Err(1);
            }
            wc_set_sel(&mut sel, &mut explicit, flag);
            k += 1;
            continue;
        }
        for &ch in a[1..].iter() {
            match ch {
                b'l' | b'w' | b'm' | b'c' | b'L' => wc_set_sel(&mut sel, &mut explicit, ch),
                _ => {
                    puts(out, "wc: invalid option -- '");
                    putc(out, ch);
                    puts(out, "'\n");
                    out.write(WC_TRY);
                    return Err(1);
                }
            }
        }
        mask |= 1u64 << k;
        k += 1;
    }
    Ok((sel, mask, files0))
}

/* `wc --files0-from=F` has to know every name before printing its first
 * result: GNU derives the numeric column width from the total size of all
 * regular files in the list.  Keep the NUL-separated list in a fixed arena
 * (the same allocator-free approach `sort --files0-from` uses). */
const WC_F0_BYTES: usize = 64 * 1024;
const WC_F0_NAMES: usize = 1024;

struct WcF0Store {
    data: core::cell::UnsafeCell<[u8; WC_F0_BYTES]>,
    spans: core::cell::UnsafeCell<[(u32, u32); WC_F0_NAMES]>,
}

unsafe impl Sync for WcF0Store {}

static WC_F0: WcF0Store = WcF0Store {
    data: core::cell::UnsafeCell::new([0u8; WC_F0_BYTES]),
    spans: core::cell::UnsafeCell::new([(0, 0); WC_F0_NAMES]),
};

fn wc_f0_store(count: &mut usize, arena: &mut usize, tok: &[u8]) -> bool {
    if *count >= WC_F0_NAMES || *arena + tok.len() > WC_F0_BYTES {
        return false;
    }
    unsafe {
        let dst = (WC_F0.data.get() as *mut u8).add(*arena);
        for (k, &b) in tok.iter().enumerate() {
            *dst.add(k) = b;
        }
        *((WC_F0.spans.get() as *mut (u32, u32)).add(*count)) =
            (*arena as u32, tok.len() as u32);
    }
    *arena += tok.len();
    *count += 1;
    true
}

fn wc_f0_name(i: usize) -> &'static [u8] {
    unsafe {
        let sp = *((WC_F0.spans.get() as *const (u32, u32)).add(i));
        core::slice::from_raw_parts(
            (WC_F0.data.get() as *const u8).add(sp.0 as usize),
            sp.1 as usize,
        )
    }
}

fn wc_f0_feed(
    chunk: &[u8],
    tok: &mut [u8; PATH_MAX],
    tlen: &mut usize,
    count: &mut usize,
    arena: &mut usize,
    too_long: &mut bool,
) -> bool {
    for &b in chunk {
        if b == 0 {
            if !wc_f0_store(count, arena, &tok[..*tlen]) {
                return false;
            }
            *tlen = 0;
        } else if *tlen < PATH_MAX {
            tok[*tlen] = b;
            *tlen += 1;
        } else {
            *too_long = true;
            return false;
        }
    }
    true
}

/// Read the NUL-separated name list from `src` (`-` means stdin).  Returns
/// `None` after printing a diagnostic when the list itself cannot be read.
fn wc_read_files0(
    shell: &mut Shell,
    src: &[u8],
    stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> Option<usize> {
    let mut tok = [0u8; PATH_MAX];
    let mut tlen = 0usize;
    let mut count = 0usize;
    let mut arena = 0usize;
    let mut too_long = false;
    let mut buf = [0u8; fs::IO_MAX];
    if src == b"-" {
        loop {
            let n = stdin.read(&mut buf);
            if n == 0 {
                break;
            }
            if !wc_f0_feed(&buf[..n], &mut tok, &mut tlen, &mut count, &mut arena, &mut too_long) {
                if too_long {
                    puts(out, "wc: file name too long\n");
                } else {
                    puts(out, "wc: too many file names\n");
                }
                return None;
            }
        }
    } else {
        if src.is_empty() {
            puts(out, "wc: cannot open '' for reading: No such file or directory\n");
            return None;
        }
        let mut abs = [0u8; PATH_MAX];
        let n = shell.abs_path(src, &mut abs);
        if n == 0 {
            puts(out, "wc: cannot open '");
            putb(out, src);
            puts(out, "' for reading: No such file or directory\n");
            return None;
        }
        let ap = to_str(&abs[..n]);
        match fs::stat(ap) {
            None => {
                puts(out, "wc: cannot open '");
                putb(out, src);
                puts(out, "' for reading: No such file or directory\n");
                return None;
            }
            Some(st) if st.mode == fs::MODE_DIR => {
                puts(out, "wc: ");
                putb(out, src);
                puts(out, ": read error: Is a directory\n");
                return None;
            }
            Some(_) => {}
        }
        let fd = match fs::open(ap, false) {
            Some(f) => f,
            None => {
                puts(out, "wc: cannot open '");
                putb(out, src);
                puts(out, "' for reading: Permission denied\n");
                return None;
            }
        };
        loop {
            let r = fs::read(fd, &mut buf);
            if r < 0 {
                fs::close(fd);
                puts(out, "wc: ");
                putb(out, src);
                puts(out, ": read error: Input/output error\n");
                return None;
            }
            if r == 0 {
                break;
            }
            if !wc_f0_feed(&buf[..r as usize], &mut tok, &mut tlen, &mut count, &mut arena, &mut too_long) {
                fs::close(fd);
                if too_long {
                    puts(out, "wc: file name too long\n");
                } else {
                    puts(out, "wc: too many file names\n");
                }
                return None;
            }
        }
        fs::close(fd);
    }
    if tlen > 0 {
        if !wc_f0_store(&mut count, &mut arena, &tok[..tlen]) {
            puts(out, "wc: too many file names\n");
            return None;
        }
    }
    Some(count)
}

fn wc_files0_width(shell: &Shell, count: usize, sel: WcSel, list_stdin: bool) -> usize {
    let cols = usize::from(sel.lines)
        + usize::from(sel.words)
        + usize::from(sel.chars)
        + usize::from(sel.bytes)
        + usize::from(sel.max_line);
    if count == 1 && cols == 1 {
        return 1;
    }
    let mut min_width = 1usize;
    let mut regular_total = 0u64;
    for k in 0..count {
        let a = wc_f0_name(k);
        if a.is_empty() || (list_stdin && a == b"-") {
            continue;
        }
        if a == b"-" {
            min_width = 7;
            continue;
        }
        let mut abs = [0u8; PATH_MAX];
        let n = shell.abs_path(a, &mut abs);
        if n == 0 {
            continue;
        }
        let ap = to_str(&abs[..n]);
        match fs::stat(ap) {
            Some(st) if st.mode == fs::MODE_FILE => {
                regular_total = regular_total.saturating_add(st.size);
            }
            Some(_) => min_width = 7,
            None => {}
        }
    }
    let mut width = wc_decimal_width(regular_total);
    if width < min_width {
        width = min_width;
    }
    width
}

fn wc_count_stdin(stdin: &mut Stdin) -> WcCount {
    let mut c = WcCount::default();
    let mut buf = [0u8; fs::IO_MAX];
    loop {
        let r = stdin.read(&mut buf);
        if r == 0 {
            break;
        }
        c.feed(&buf[..r]);
    }
    c.finish_line_width();
    c
}

/// GNU 8.32 `--files0-from` mode: read names from a NUL-separated list,
/// process each name (with the same streaming counters as normal `wc`) and
/// keep the GNU diagnostics/exit status for empty names, missing files,
/// directories and the stdin-list `-` prohibition.
fn wc_run_files0(
    shell: &mut Shell,
    src: &[u8],
    sel: WcSel,
    stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    let count = match wc_read_files0(shell, src, stdin, out) {
        Some(n) => n,
        None => return 1,
    };
    if count == 0 {
        return 0;
    }
    let list_stdin = src == b"-";
    let width = wc_files0_width(shell, count, sel, list_stdin);
    let mut status = 0;
    let mut total = WcCount::default();
    for k in 0..count {
        let a = wc_f0_name(k);
        if a.is_empty() {
            puts(out, "wc: ");
            putb(out, src);
            putc(out, b':');
            put_dec(out, (k + 1) as u64);
            puts(out, ": invalid zero-length file name\n");
            status = 1;
            continue;
        }
        if list_stdin && a == b"-" {
            puts(out, "wc: when reading file names from stdin, no file name of '-' allowed\n");
            status = 1;
            continue;
        }
        if a == b"-" {
            let c = wc_count_stdin(stdin);
            total.merge_total(&c);
            print_wc_line(out, &c, sel, Some(b"-"), width);
            continue;
        }
        let mut abs = [0u8; PATH_MAX];
        let n = shell.abs_path(a, &mut abs);
        if n == 0 {
            puts(out, "wc: ");
            putb(out, a);
            puts(out, ": No such file or directory\n");
            status = 1;
            continue;
        }
        let ap = to_str(&abs[..n]);
        match fs::stat(ap) {
            Some(st) if st.mode == fs::MODE_DIR => {
                puts(out, "wc: ");
                putb(out, a);
                puts(out, ": Is a directory\n");
                let zero = WcCount::default();
                print_wc_line(out, &zero, sel, Some(a), width);
                status = 1;
                continue;
            }
            None => {
                puts(out, "wc: ");
                putb(out, a);
                puts(out, ": No such file or directory\n");
                status = 1;
                continue;
            }
            Some(_) => {}
        }
        let fd = match fs::open(ap, false) {
            Some(f) => f,
            None => {
                puts(out, "wc: ");
                putb(out, a);
                puts(out, ": Permission denied\n");
                status = 1;
                continue;
            }
        };
        let mut c = WcCount::default();
        let mut buf = [0u8; fs::IO_MAX];
        let mut read_err = false;
        loop {
            let r = fs::read(fd, &mut buf);
            if r < 0 {
                read_err = true;
                break;
            }
            if r == 0 {
                break;
            }
            c.feed(&buf[..r as usize]);
        }
        fs::close(fd);
        if read_err {
            puts(out, "wc: ");
            putb(out, a);
            puts(out, ": read error\n");
            status = 1;
            continue;
        }
        c.finish_line_width();
        total.merge_total(&c);
        print_wc_line(out, &c, sel, Some(a), width);
    }
    if count > 1 {
        print_wc_line(out, &total, sel, Some(b"total"), width);
    }
    status
}

/// `<cmd>: invalid option -- 'x'` followed by the usage line, which is how
/// `grep` already answers a switch it does not know.
fn bad_option(out: &mut dyn Sink, cmd: &[u8], ch: u8, usage: &[u8]) {
    putb(out, cmd);
    puts(out, ": invalid option -- '");
    putc(out, ch);
    puts(out, "'\n");
    out.write(usage);
}

/// Was argument `k` consumed as an option (so it is not an operand)?
fn arg_is_opt(mask: u64, k: usize) -> bool {
    k < 64 && mask & (1u64 << k) != 0
}

fn cmd_wc(shell: &mut Shell, cmd: &Cmd, stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let (sel, opt_mask, files0) = match parse_wc_flags(cmd, out) {
        Ok(v) => v,
        Err(code) => return code,
    };
    let mut any_file = false;
    let mut first_operand: &[u8] = b"";
    for k in 1..cmd.argc {
        if !arg_is_opt(opt_mask, k) {
            if !any_file {
                first_operand = cmd.argv[k];
            }
            any_file = true;
            break;
        }
    }
    if let Some(src) = files0 {
        if any_file {
            puts(out, "wc: extra operand '");
            putb(out, first_operand);
            puts(out, "'\nfile operands cannot be combined with --files0-from\nTry 'wc --help' for more information.\n");
            return 1;
        }
        return wc_run_files0(shell, src, sel, stdin, out);
    }
    let width = wc_number_width(shell, cmd, opt_mask, sel, stdin);
    if !any_file {
        let mut c = WcCount::default();
        let mut buf = [0u8; fs::IO_MAX];
        loop {
            let r = stdin.read(&mut buf);
            if r == 0 {
                break;
            }
            c.feed(&buf[..r]);
        }
        c.finish_line_width();
        print_wc_line(out, &c, sel, None, width);
        return 0;
    }
    let mut status = 0;
    let mut total = WcCount::default();
    let mut files = 0u32;
    for k in 1..cmd.argc {
        if arg_is_opt(opt_mask, k) {
            continue;
        }
        let a = cmd.argv[k];
        /* GNU decides whether to print a total from the operand count, not
         * successful opens: `wc missing f` still totals f, and two missing
         * operands print a zero total. */
        files += 1;
        /* GNU diagnoses an empty operand as an invalid zero-length file name
         * and emits no count row for it. Before, an empty path was normalized
         * to the current directory, so `wc -c ""` reported a directory row
         * and padded the total to seven columns. */
        if a.is_empty() {
            puts(out, "wc: invalid zero-length file name\n");
            status = 1;
            continue;
        }
        /* `cat log | wc -` is how everyone spells "count what came down the
         * pipe"; the "-" used to be opened as a file and answered
         * "wc: -: no such file" with exit 1. */
        if a == b"-" {
            let mut c = WcCount::default();
            let mut buf = [0u8; fs::IO_MAX];
            loop {
                let r = stdin.read(&mut buf);
                if r == 0 {
                    break;
                }
                c.feed(&buf[..r]);
            }
            c.finish_line_width();
            total.merge_total(&c);
            print_wc_line(out, &c, sel, Some(b"-"), width);
            continue;
        }
        let mut abs = [0u8; PATH_MAX];
        let n = shell.abs_path(a, &mut abs);
        let ap = to_str(&abs[..n]);
        /* A directory is not a zero-byte file: `wc /tmp` answered "no such
         * file", the same wrong diagnosis `cat`, `head` and `tail` used to
         * give. Ask stat first and name what the operand really is. */
        match fs::stat(ap) {
            Some(st) if st.mode == fs::MODE_DIR => {
                /* GNU diagnoses the directory and still emits a zero row for
                 * it (and includes that row in the file count/total). */
                puts(out, "wc: ");
                putb(out, a);
                puts(out, ": Is a directory\n");
                let zero = WcCount::default();
                print_wc_line(out, &zero, sel, Some(a), width);
                status = 1;
                continue;
            }
            None => {
                puts(out, "wc: ");
                putb(out, a);
                puts(out, ": No such file or directory\n");
                status = 1;
                continue;
            }
            Some(_) => {}
        }
        /* `wc` used to hand every file to a single 4 KiB buffer: a 20 KiB log
         * was reported as 4096 bytes with the line/word counts of its first
         * block, and a missing file came out as an empty one with exit 0. */
        let fd = match fs::open(ap, false) {
            Some(f) => f,
            None => {
                puts(out, "wc: ");
                putb(out, a);
                puts(out, ": No such file or directory\n");
                status = 1;
                continue;
            }
        };
        let mut c = WcCount::default();
        let mut buf = [0u8; fs::IO_MAX];
        loop {
            let r = fs::read(fd, &mut buf);
            if r < 0 {
                puts(out, "wc: ");
                putb(out, a);
                puts(out, ": read error\n");
                status = 1;
                break;
            }
            if r == 0 {
                break;
            }
            c.feed(&buf[..r as usize]);
        }
        fs::close(fd);
        c.finish_line_width();
        total.merge_total(&c);
        print_wc_line(out, &c, sel, Some(a), width);
    }
    if files > 1 {
        print_wc_line(out, &total, sel, Some(b"total"), width);
    }
    status
}

/// Offset of the first byte of the last `lines` lines of `data`.
///
/// A file that ends in a newline has one more line terminator than it has
/// lines, so the terminating newline of the final line is not counted as the
/// separator in front of a line that does not exist.
fn tail_start(data: &[u8], lines: usize, delim: u8) -> usize {
    if data.is_empty() || lines == 0 {
        return data.len();
    }
    let trailing = data[data.len() - 1] == delim;
    let target = lines + usize::from(trailing);
    let mut seen = 0usize;
    let mut i = data.len();
    while i > 0 {
        i -= 1;
        if data[i] == delim {
            seen += 1;
            if seen == target {
                return i + 1;
            }
        }
    }
    0
}

/* Only the stdin payload is printed from memory here (a pipe hands over at
 * most one block), and the old version kept line starts in a fixed
 * 256-entry table, so `head -n 300` of a long log silently stopped at 256
 * lines. Find the bounds by scanning instead. */
/// Offset of the (1-based) `n`th line of `data`, i.e. where `tail -n +N`
/// starts. A buffer that does not hold that many lines yields its length, so
/// the caller prints nothing instead of repeating the last line.
fn line_start(data: &[u8], n: usize, delim: u8) -> usize {
    if n <= 1 {
        return 0;
    }
    let mut seen = 0usize;
    for (i, &b) in data.iter().enumerate() {
        if b == delim {
            seen += 1;
            if seen == n - 1 {
                return i + 1;
            }
        }
    }
    data.len()
}

/* `head -c N` / `tail -c N`: first / last N bytes. Line counting answers "how
 * many records", but a log tail is often asked for in bytes, and both commands
 * refused `-c` outright. The byte paths below are the streaming forms of the
 * line paths: `head` stops after N bytes, `tail` seeks to size-N.
 *
 * The signed spellings are the ones a log reader actually needs and neither
 * command could express: `head -c -N` / `head -n -N` drop a trailer ("all but
 * the last N"), and `tail -c +N` / `tail -n +N` start at a known offset, which
 * is how a script resumes after the part it has already read. */
#[derive(Clone, Copy)]
enum ByteLimit {
    First(usize),
    AllBut(usize),
}

#[derive(Clone, Copy)]
enum ByteFrom {
    Last(usize),
    From(usize),
}

/// Read a stream into `buf` until it fills up or the writer closes; returns
/// how much landed in the buffer. Input longer than the buffer is cut.
fn slurp(stdin: &mut Stdin, buf: &mut [u8]) -> usize {
    let mut n = 0usize;
    loop {
        let r = stdin.read(&mut buf[n..]);
        if r == 0 {
            break;
        }
        n += r;
        if n == buf.len() {
            break;
        }
    }
    n
}

/// Per-invocation state for `head`/`tail` file headers. GNU prints
/// `==> NAME <==` before every successfully opened operand when there are
/// several operands (unless `-q`) or when `-v` is given. Only a file that
/// actually opened prints a header, and every header after the first is
/// preceded by one newline (so a newline-terminated file gets a blank line;
/// one without a final newline just gets its line terminated).
struct Hdr {
    enabled: bool,
    started: bool,
}

fn hdr_emit(hdr: &mut Hdr, out: &mut dyn Sink, path: &[u8]) {
    if !hdr.enabled {
        return;
    }
    if hdr.started {
        out.write(b"\n");
    }
    out.write(b"==> ");
    if path == b"-" {
        out.write(b"standard input");
    } else {
        out.write(path);
    }
    out.write(b" <==\n");
    hdr.started = true;
}

fn head_file_bytes(shell: &Shell, path: &[u8], lim: ByteLimit, hdr: &mut Hdr, out: &mut dyn Sink) -> i32 {
    if path.is_empty() {
        read_open_diag("head", path, out);
        return 1;
    }
    let mut abs = [0u8; PATH_MAX];
    let n = shell.abs_path(path, &mut abs);
    if n == 0 {
        puts(out, "head: bad path\n");
        return 1;
    }
    let ap = to_str(&abs[..n]);
    if let Some(st) = fs::stat(ap) {
        if st.mode == fs::MODE_DIR {
            hdr_emit(hdr, out, path);
            read_dir_diag("head", path, out);
            return 1;
        }
    }
    let fd = match fs::open(ap, false) {
        Some(f) => f,
        None => {
            read_open_diag("head", path, out);
            return 1;
        }
    };
    hdr_emit(hdr, out, path);
    let limit = match lim {
        ByteLimit::First(v) => v as u64,
        ByteLimit::AllBut(v) => match fs::lseek(fd, 0, fs::SEEK_END) {
            size if size >= 0 => (size as u64).saturating_sub(v as u64),
            _ => 0,
        },
    };
    if fs::lseek(fd, 0, fs::SEEK_SET) < 0 {
        fs::close(fd);
        puts(out, "head: seek error\n");
        return 1;
    }
    let status = dump_prefix(fd, limit as usize, out, b"head", path);
    fs::close(fd);
    status
}

fn head_stream_bytes(stdin: &mut Stdin, lim: ByteLimit, hdr: &mut Hdr, out: &mut dyn Sink) -> i32 {
    hdr_emit(hdr, out, b"-");
    match lim {
        ByteLimit::First(0) => 0,
        ByteLimit::First(bytes) => {
            let mut buf = [0u8; fs::IO_MAX];
            let mut left = bytes;
            while left > 0 {
                let want = left.min(buf.len());
                let r = stdin.read(&mut buf[..want]);
                if r == 0 {
                    break;
                }
                out.write(&buf[..r]);
                left -= r;
            }
            0
        }
        /* "All but the last N" is only decidable once the input ends, so the
         * stream is materialised - at most SPILL_RAM, like `tail` on a stream. */
        ByteLimit::AllBut(bytes) => {
            let mut buf = [0u8; super::SPILL_RAM];
            let n = slurp(stdin, &mut buf);
            out.write(&buf[..n.saturating_sub(bytes)]);
            0
        }
    }
}

fn tail_file_bytes(shell: &Shell, path: &[u8], from: ByteFrom, hdr: &mut Hdr, out: &mut dyn Sink) -> i32 {
    if path.is_empty() {
        read_open_diag("tail", path, out);
        return 1;
    }
    let mut abs = [0u8; PATH_MAX];
    let n = shell.abs_path(path, &mut abs);
    if n == 0 {
        puts(out, "tail: bad path\n");
        return 1;
    }
    /* A directory is not "no such file": see `head_file`. GNU tail -c
     * treats the EISDIR read as fatal and stops before later operands
     * (unlike tail -n, which keeps going), reported to cmd_tail as 2. */
    if let Some(st) = fs::stat(to_str(&abs[..n])) {
        if st.mode == fs::MODE_DIR {
            hdr_emit(hdr, out, path);
            read_dir_diag("tail", path, out);
            return 2;
        }
    }
    let fd = match fs::open(to_str(&abs[..n]), false) {
        Some(f) => f,
        None => {
            read_open_diag("tail", path, out);
            return 1;
        }
    };
    hdr_emit(hdr, out, path);
    let status = tail_fd_bytes(fd, from, out);
    fs::close(fd);
    status
}

fn tail_fd_bytes(fd: u64, from: ByteFrom, out: &mut dyn Sink) -> i32 {
    let size = match fs::lseek(fd, 0, fs::SEEK_END) {
        v if v >= 0 => v as u64,
        _ => return 0,
    };
    let start = match from {
        ByteFrom::Last(bytes) => size.saturating_sub(bytes as u64),
        /* `+N` counts from one, like every other line/byte number here. */
        ByteFrom::From(nth) => (nth as u64).saturating_sub(1).min(size),
    };
    if start >= size {
        return 0;
    }
    if fs::lseek(fd, start as i64, fs::SEEK_SET) < 0 {
        puts(out, "tail: seek error\n");
        return 1;
    }
    dump_fd(fd, out, b"tail")
}

fn tail_stream_bytes(stdin: &mut Stdin, from: ByteFrom, hdr: &mut Hdr, out: &mut dyn Sink) -> i32 {
    hdr_emit(hdr, out, b"-");
    if let Some(fd) = stdin.fd() {
        return tail_fd_bytes(fd, from, out);
    }
    let mut buf = [0u8; super::SPILL_RAM];
    let n = slurp(stdin, &mut buf);
    let start = match from {
        ByteFrom::Last(bytes) => n.saturating_sub(bytes),
        ByteFrom::From(nth) => nth.saturating_sub(1).min(n),
    };
    out.write(&buf[start..n]);
    0
}

/// Copy at most `bytes` bytes of an open descriptor to `out`.
fn dump_prefix(fd: u64, bytes: usize, out: &mut dyn Sink, name: &[u8], path: &[u8]) -> i32 {
    let mut buf = [0u8; fs::IO_MAX];
    let mut left = bytes;
    while left > 0 {
        let want = left.min(buf.len());
        let r = fs::read(fd, &mut buf[..want]);
        if r < 0 {
            putb(out, name);
            puts(out, ": ");
            putb(out, path);
            puts(out, ": read error\n");
            return 1;
        }
        if r == 0 {
            break;
        }
        out.write(&buf[..r as usize]);
        left -= r as usize;
    }
    0
}

/// Copy an open descriptor from its current offset to the end.
fn dump_fd(fd: u64, out: &mut dyn Sink, name: &[u8]) -> i32 {
    let mut buf = [0u8; fs::IO_MAX];
    loop {
        let r = fs::read(fd, &mut buf);
        if r < 0 {
            putb(out, name);
            puts(out, ": read error\n");
            return 1;
        }
        if r == 0 {
            return 0;
        }
        out.write(&buf[..r as usize]);
    }
}

/* `-n` accepts both the glued form (`-n3`) and the split one (`-n 3`), and the
 * historical bare form (`-3`). Without the bare form `head -3 file` parsed
 * `-3` as a file name: it printed "head: -3: no such file" and then dumped the
 * default ten lines of the real file, so the count the user asked for was
 * silently replaced by ten.
 *
 * The result tells the caller *why* it did not get a count: `head -n` with
 * nothing after it, and `head -n abc`, both used to fall through to the operand
 * loop and be reported as missing files. */
enum NOpt<'a> {
    Count(usize, usize),
    Missing,
    Bad(&'a [u8]),
    NotOpt,
}

fn n_option<'a>(cmd: &Cmd<'a>, k: usize) -> NOpt<'a> {
    let count = |b: &[u8]| -> Option<usize> {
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
    };
    let a = cmd.argv[k];
    if a.len() < 2 || a[0] != b'-' {
        return NOpt::NotOpt;
    }
    if a[1] != b'n' {
        return match count(&a[1..]) {
            Some(v) => NOpt::Count(v, 1),
            None => NOpt::NotOpt,
        };
    }
    if a.len() > 2 {
        return match count(&a[2..]) {
            Some(v) => NOpt::Count(v, 1),
            None => NOpt::Bad(&a[2..]),
        };
    }
    if k + 1 >= cmd.argc {
        return NOpt::Missing;
    }
    match count(cmd.argv[k + 1]) {
        Some(v) => NOpt::Count(v, 2),
        None => NOpt::Bad(cmd.argv[k + 1]),
    }
}

/* `head`/`tail` could only count lines, so `tail -c 200 access.log` looked for
 * a file called "-c" and then dumped ten lines of the log: the byte count a
 * user needs for a log tail was silently replaced by a line count. Track which
 * unit was asked for; the last of `-n`/`-c` wins, as in GNU.
 *
 * A count may also carry a sign. `head` reads a minus as "all but the last N"
 * and `tail` reads a plus as "start at N", which is how a script resumes where
 * it stopped reading. The sign that means nothing for the command at hand is
 * refused instead of being dropped: `head -c +5` and `head -c 5` differ in
 * which end of the file survives, so guessing is worse than an error. */
#[derive(Clone, Copy, PartialEq)]
enum Sign {
    Plain,
    Plus,
    Minus,
}

#[derive(Clone, Copy)]
enum HTMode {
    Lines(usize),
    Bytes(usize),
    LinesFrom(usize),
    LinesAllBut(usize),
    BytesFrom(usize),
    BytesAllBut(usize),
}

/// `[+-]?digits[suffix]`, the count syntax GNU `head`/`tail` accept.
/// Suffixes follow coreutils' human-count table: `b` is 512-byte blocks,
/// bare `k`/`K` (and `KiB`) are powers of 1024, and `kB`/`KB`/`MB`/`GB`...
/// are powers of 1000. Overflow is refused instead of wrapping to a small
/// count, which used to make `head -n 99999999999999999999` look like it
/// asked for a few lines.
#[derive(Clone, Copy, PartialEq)]
enum HtNumErr {
    Invalid,
    Overflow,
}

/// `[+-]?digits[suffix]`, the count syntax GNU `head`/`tail` accept.
/// Suffixes follow coreutils' human-count table: `b` is 512-byte blocks,
/// bare `k`/`K` (and `KiB`) are powers of 1024, and `kB`/`KB`/`MB`/`GB`...
/// are powers of 1000. Overflow is reported separately so diagnostics can
/// append GNU's `: Value too large for defined data type`.
fn parse_ht_count(b: &[u8]) -> Result<(Sign, usize), HtNumErr> {
    let (sign, digits) = match b.first() {
        Some(b'+') => (Sign::Plus, &b[1..]),
        Some(b'-') => (Sign::Minus, &b[1..]),
        _ => (Sign::Plain, b),
    };
    let mut i = 0usize;
    let mut v: u128 = 0;
    while i < digits.len() && digits[i].is_ascii_digit() {
        v = match v.checked_mul(10).and_then(|x| x.checked_add((digits[i] - b'0') as u128)) {
            Some(x) => x,
            None => return Err(HtNumErr::Overflow),
        };
        i += 1;
    }
    if i == 0 {
        return Err(HtNumErr::Invalid);
    }
    let mult: u128 = match &digits[i..] {
        b"" => 1,
        b"b" => 512,
        b"k" | b"K" | b"KiB" => 1024,
        b"kB" | b"KB" => 1000,
        b"m" | b"M" | b"MiB" => 1024 * 1024,
        b"mB" | b"MB" => 1000 * 1000,
        b"G" | b"GiB" => 1024 * 1024 * 1024,
        b"GB" => 1000 * 1000 * 1000,
        b"T" | b"TiB" => 1024u128 * 1024 * 1024 * 1024,
        b"TB" => 1000u128 * 1000 * 1000 * 1000,
        b"P" | b"PiB" => 1024u128 * 1024 * 1024 * 1024 * 1024,
        b"PB" => 1000u128 * 1000 * 1000 * 1000 * 1000,
        b"E" | b"EiB" => 1024u128 * 1024 * 1024 * 1024 * 1024 * 1024,
        b"EB" => 1000u128 * 1000 * 1000 * 1000 * 1000 * 1000,
        _ => return Err(HtNumErr::Invalid),
    };
    let total = match v.checked_mul(mult) {
        Some(x) => x,
        None => return Err(HtNumErr::Overflow),
    };
    match usize::try_from(total) {
        Ok(x) => Ok((sign, x)),
        Err(_) => Err(HtNumErr::Overflow),
    }
}

/// Map a parsed count onto the command's mode. GNU `head` accepts `+N` as a
/// plain "first N" (same as unsigned), `head -N` means all but the last N,
/// `tail +N` counts from line/byte N, and any other sign for `tail` is the
/// last N.
fn mode_from(tail: bool, unit: u8, sign: Sign, v: usize) -> HTMode {
    let bytes = unit == b'c';
    match (tail, sign) {
        (false, Sign::Minus) => {
            if bytes {
                HTMode::BytesAllBut(v)
            } else {
                HTMode::LinesAllBut(v)
            }
        }
        (false, _) => {
            if bytes {
                HTMode::Bytes(v)
            } else {
                HTMode::Lines(v)
            }
        }
        (true, Sign::Plus) => {
            if bytes {
                HTMode::BytesFrom(v)
            } else {
                HTMode::LinesFrom(v)
            }
        }
        (true, _) => {
            if bytes {
                HTMode::Bytes(v)
            } else {
                HTMode::Lines(v)
            }
        }
    }
}

/* `head`/`tail` used to read each file through one 4 KiB buffer, so both
 * commands only ever answered about the first block: `tail -n 3` of a 20 KiB
 * log printed lines from the head of the file and called it done. Stream the
 * file instead - `head` stops as soon as it has enough lines, `tail` walks
 * back from the end in blocks to find its start offset first. */
#[derive(Clone, Copy)]
enum LineLimit {
    First(usize),
    AllBut(usize),
}

#[derive(Clone, Copy)]
enum LineFrom {
    Last(usize),
    From(usize),
}

/// Byte offset of the first byte of the last `lines` lines of a `size`-byte
/// file behind `fd`, or the size when `lines` is zero. Shared: `tail` starts
/// printing there, and `head -n -N` stops there.
fn tail_start_fd(fd: u64, size: u64, lines: usize, delim: u8) -> u64 {
    if lines == 0 {
        return size;
    }
    if size == 0 {
        return 0;
    }
    // A trailing newline closes the last line; it does not open a new one.
    let mut trailing = false;
    if fs::lseek(fd, -1, fs::SEEK_END) >= 0 {
        let mut one = [0u8; 1];
        if fs::read(fd, &mut one) == 1 && one[0] == delim {
            trailing = true;
        }
    }
    let target = lines + usize::from(trailing);
    let mut buf = [0u8; fs::IO_MAX];
    let mut pos = size;
    let mut seen = 0usize;
    while pos > 0 {
        let chunk = (pos.min(fs::IO_MAX as u64)) as usize;
        let base = pos - chunk as u64;
        if fs::lseek(fd, base as i64, fs::SEEK_SET) < 0 {
            return 0;
        }
        let mut got = 0usize;
        while got < chunk {
            let r = fs::read(fd, &mut buf[got..chunk]);
            if r <= 0 {
                break;
            }
            got += r as usize;
        }
        let mut i = got;
        while i > 0 {
            i -= 1;
            if buf[i] == delim {
                seen += 1;
                if seen == target {
                    return base + i as u64 + 1;
                }
            }
        }
        pos = base;
    }
    0
}

/// Byte offset of the 1-based `n`th line of the file behind `fd`. `None` means
/// the file holds fewer lines, so `tail -n +N` has nothing to print.
fn line_start_fd(fd: u64, n: usize, delim: u8) -> Option<u64> {
    if n <= 1 {
        return Some(0);
    }
    if fs::lseek(fd, 0, fs::SEEK_SET) < 0 {
        return None;
    }
    let mut buf = [0u8; fs::IO_MAX];
    let mut base = 0u64;
    let mut seen = 0usize;
    loop {
        let r = fs::read(fd, &mut buf);
        if r <= 0 {
            return None;
        }
        for (i, &b) in buf[..r as usize].iter().enumerate() {
            if b == delim {
                seen += 1;
                if seen == n - 1 {
                    return Some(base + i as u64 + 1);
                }
            }
        }
        base += r as u64;
    }
}

fn read_open_diag(prog: &str, path: &[u8], out: &mut dyn Sink) {
    puts(out, prog);
    puts(out, ": cannot open '");
    putb(out, path);
    puts(out, "' for reading: No such file or directory\n");
}

fn read_dir_diag(prog: &str, path: &[u8], out: &mut dyn Sink) {
    puts(out, prog);
    puts(out, ": error reading '");
    putb(out, path);
    puts(out, "': Is a directory\n");
}

fn head_file(shell: &Shell, path: &[u8], lim: LineLimit, hdr: &mut Hdr, out: &mut dyn Sink, delim: u8) -> i32 {
    if path.is_empty() {
        read_open_diag("head", path, out);
        return 1;
    }
    let mut abs = [0u8; PATH_MAX];
    let n = shell.abs_path(path, &mut abs);
    if n == 0 {
        puts(out, "head: bad path\n");
        return 1;
    }
    let ap = to_str(&abs[..n]);
    /* A directory opens on this VFS and only the reads fail, so `head /dir`
     * fell into the open-error branch and called a directory "no such
     * file". Ask stat first, like `cat` does, and name what it is. */
    if let Some(st) = fs::stat(ap) {
        if st.mode == fs::MODE_DIR {
            hdr_emit(hdr, out, path);
            read_dir_diag("head", path, out);
            return 1;
        }
    }
    let fd = match fs::open(ap, false) {
        Some(f) => f,
        None => {
            read_open_diag("head", path, out);
            return 1;
        }
    };
    hdr_emit(hdr, out, path);
    let status = match lim {
        LineLimit::AllBut(lines) => match fs::lseek(fd, 0, fs::SEEK_END) {
            size if size >= 0 => {
                let stop = tail_start_fd(fd, size as u64, lines, delim);
                if fs::lseek(fd, 0, fs::SEEK_SET) < 0 {
                    puts(out, "head: seek error\n");
                    1
                } else {
                    dump_prefix(fd, stop as usize, out, b"head", path)
                }
            }
            _ => {
                puts(out, "head: seek error\n");
                1
            }
        },
        LineLimit::First(lines) => {
            let mut buf = [0u8; fs::IO_MAX];
            let mut seen = 0usize;
            let mut status = 0;
            while seen < lines {
                let r = fs::read(fd, &mut buf);
                if r < 0 {
                    puts(out, "head: ");
                    putb(out, path);
                    puts(out, ": read error\n");
                    status = 1;
                    break;
                }
                if r == 0 {
                    break;
                }
                let n = r as usize;
                let mut end = n;
                for i in 0..n {
                    if buf[i] == delim {
                        seen += 1;
                        if seen == lines {
                            end = i + 1;
                            break;
                        }
                    }
                }
                out.write(&buf[..end]);
                if seen >= lines {
                    break;
                }
            }
            status
        }
    };
    fs::close(fd);
    status
}

fn tail_file(shell: &Shell, path: &[u8], from: LineFrom, hdr: &mut Hdr, out: &mut dyn Sink, delim: u8) -> i32 {
    if path.is_empty() {
        read_open_diag("tail", path, out);
        return 1;
    }
    let mut abs = [0u8; PATH_MAX];
    let n = shell.abs_path(path, &mut abs);
    if n == 0 {
        puts(out, "tail: bad path\n");
        return 1;
    }
    let ap = to_str(&abs[..n]);
    /* A directory is not "no such file": see `head_file`. */
    if let Some(st) = fs::stat(ap) {
        if st.mode == fs::MODE_DIR {
            hdr_emit(hdr, out, path);
            read_dir_diag("tail", path, out);
            return 1;
        }
    }
    let fd = match fs::open(ap, false) {
        Some(f) => f,
        None => {
            read_open_diag("tail", path, out);
            return 1;
        }
    };
    hdr_emit(hdr, out, path);
    let status = tail_fd(fd, from, out, delim);
    fs::close(fd);
    status
}

/// Last `lines` lines, or everything from line `n` on, of an open file. Split
/// out of [`tail_file`] so `tail` can run on the descriptor a pipeline stage
/// left behind, instead of on the 4 KiB slice its stdin used to be.
fn tail_fd(fd: u64, from: LineFrom, out: &mut dyn Sink, delim: u8) -> i32 {
    let size = match fs::lseek(fd, 0, fs::SEEK_END) {
        v if v >= 0 => v as u64,
        _ => 0,
    };
    let start = match from {
        LineFrom::Last(lines) => tail_start_fd(fd, size, lines, delim),
        LineFrom::From(n) => match line_start_fd(fd, n, delim) {
            Some(s) => s,
            None => return 0,
        },
    };
    if start >= size {
        return 0;
    }
    if fs::lseek(fd, start as i64, fs::SEEK_SET) < 0 {
        puts(out, "tail: seek error\n");
        return 1;
    }
    dump_fd(fd, out, b"tail")
}

/// The first `lines` lines of a stream, read in chunks so a long input is only
/// pulled as far as the last line that gets printed, or everything except the
/// last `lines` lines, which can only be decided at end of input.
fn head_stream(stdin: &mut Stdin, lim: LineLimit, hdr: &mut Hdr, out: &mut dyn Sink, delim: u8) -> i32 {
    hdr_emit(hdr, out, b"-");
    match lim {
        LineLimit::First(0) => 0,
        LineLimit::First(lines) => {
            let mut buf = [0u8; fs::IO_MAX];
            let mut seen = 0usize;
            loop {
                let r = stdin.read(&mut buf);
                if r == 0 {
                    break;
                }
                let mut end = r;
                for i in 0..r {
                    if buf[i] == delim {
                        seen += 1;
                        if seen == lines {
                            end = i + 1;
                            break;
                        }
                    }
                }
                out.write(&buf[..end]);
                if seen >= lines {
                    break;
                }
            }
            0
        }
        LineLimit::AllBut(lines) => {
            let mut buf = [0u8; super::SPILL_RAM];
            let n = slurp(stdin, &mut buf);
            let stop = tail_start(&buf[..n], lines, delim);
            out.write(&buf[..stop]);
            0
        }
    }
}

/* Options are scanned here once for both `head` and `tail`; the returned mask
 * marks the argument positions that were taken as options, so the caller only
 * walks real operands.
 *
 * `--` ends the options. Neither command knew it: `head -n 2 -- log` opened an
 * operand called "--", printed "head: --: no such file" and still dumped the
 * file, so a correct invocation exited 1 and broke the `&&` chain. A second
 * `-n` overrides the first instead of being read as a file name, which is what
 * GNU head/tail do.
 *
 * GNU's `-q`/`-v` (and `--quiet`/`--silent`/`--verbose`) select file
 * headers, and `-n`/`-c` also accept `--lines`/`--bytes` (with `=` or a
 * separate value). Options may be interleaved with operands, matching GNU
 * getopt permutation. Unknown switches and `-n` without a usable count are
 * usage errors rather than missing files. */
#[derive(Clone, Copy, PartialEq)]
enum HeaderMode {
    Default,
    Quiet,
    Verbose,
}

fn ht_set_count(
    out: &mut dyn Sink,
    name: &[u8],
    mode: &mut HTMode,
    tail: bool,
    unit: u8,
    raw: &[u8],
) -> Result<(), i32> {
    match parse_ht_count(raw) {
        Ok((sign, v)) => {
            *mode = mode_from(tail, unit, sign, v);
            Ok(())
        }
        Err(HtNumErr::Invalid) => {
            putb(out, name);
            puts(out, if unit == b'c' {
                ": invalid number of bytes: '"
            } else {
                ": invalid number of lines: '"
            });
            let mut shown = raw;
            if shown.first() == Some(&b'-') {
                shown = &shown[1..];
            }
            putb(out, shown);
            puts(out, "'\n");
            Err(1)
        }
        Err(HtNumErr::Overflow) => {
            putb(out, name);
            puts(out, if unit == b'c' {
                ": invalid number of bytes: '"
            } else {
                ": invalid number of lines: '"
            });
            let mut shown = raw;
            /* GNU strips a leading '-' from the overflow diagnostic but
             * keeps '+' (`-n +999...` says '+999...'). */
            if shown.first() == Some(&b'-') {
                shown = &shown[1..];
            }
            putb(out, shown);
            puts(out, "': Value too large for defined data type\n");
            Err(1)
        }
    }
}

fn ht_try(out: &mut dyn Sink, name: &[u8]) {
    out.write(b"Try '");
    putb(out, name);
    out.write(b" --help' for more information.\n");
}

fn ht_usage_error(out: &mut dyn Sink, name: &[u8], msg: &[u8]) -> i32 {
    putb(out, name);
    out.write(b": ");
    out.write(msg);
    out.write(b"\nTry '");
    putb(out, name);
    out.write(b" --help' for more information.\n");
    1
}

const HEAD_HELP: &[u8] = br#"Usage: head [OPTION]... [FILE]...
Print the first 10 lines of each FILE to standard output.
With more than one FILE, precede each with a header giving the file name.

With no FILE, or when FILE is -, read standard input.

Mandatory arguments to long options are mandatory for short options too.
  -c, --bytes=[-]NUM       print the first NUM bytes of each file;
                             with the leading '-', print all but the last
                             NUM bytes of each file
  -n, --lines=[-]NUM       print the first NUM lines instead of the first 10;
                             with the leading '-', print all but the last
                             NUM lines of each file
  -q, --quiet, --silent    never print headers giving file names
  -v, --verbose            always print headers giving file names
  -z, --zero-terminated    line delimiter is NUL, not newline
      --help     display this help and exit
      --version  output version information and exit

NUM may have a multiplier suffix:
b 512, kB 1000, K 1024, MB 1000*1000, M 1024*1024,
GB 1000*1000*1000, G 1024*1024*1024, and so on for T, P, E, Z, Y.
Binary prefixes can be used, too: KiB=K, MiB=M, and so on.

GNU coreutils online help: <https://www.gnu.org/software/coreutils/>
Report any translation bugs to <https://translationproject.org/team/>
Full documentation <https://www.gnu.org/software/coreutils/head>
or available locally via: info '(coreutils) head invocation'
"#;
const TAIL_HELP: &[u8] = br#"Usage: tail [OPTION]... [FILE]...
Print the last 10 lines of each FILE to standard output.
With more than one FILE, precede each with a header giving the file name.

With no FILE, or when FILE is -, read standard input.

Mandatory arguments to long options are mandatory for short options too.
  -c, --bytes=[+]NUM       output the last NUM bytes; or use -c +NUM to
                             output starting with byte NUM of each file
  -f, --follow[={name|descriptor}]
                           output appended data as the file grows;
                             an absent option argument means 'descriptor'
  -F                       same as --follow=name --retry
  -n, --lines=[+]NUM       output the last NUM lines, instead of the last 10;
                             or use -n +NUM to output starting with line NUM
      --max-unchanged-stats=N
                           with --follow=name, reopen a FILE which has not
                             changed size after N (default 5) iterations
                             to see if it has been unlinked or renamed
                             (this is the usual case of rotated log files);
                             with inotify, this option is rarely useful
      --pid=PID            with -f, terminate after process ID, PID dies
  -q, --quiet, --silent    never output headers giving file names
      --retry              keep trying to open a file if it is inaccessible
  -s, --sleep-interval=N   with -f, sleep for approximately N seconds
                             (default 1.0) between iterations;
                             with inotify and --pid=P, check process P at
                             least once every N seconds
  -v, --verbose            always output headers giving file names
  -z, --zero-terminated    line delimiter is NUL, not newline
      --help     display this help and exit
      --version  output version information and exit

NUM may have a multiplier suffix:
b 512, kB 1000, K 1024, MB 1000*1000, M 1024*1024,
GB 1000*1000*1000, G 1024*1024*1024, and so on for T, P, E, Z, Y.
Binary prefixes can be used, too: KiB=K, MiB=M, and so on.

With --follow (-f), tail defaults to following the file descriptor, which
means that even if a tail'ed file is renamed, tail will continue to track
its end.  This default behavior is not desirable when you really want to
track the actual name of the file, not the file descriptor (e.g., log
rotation).  Use --follow=name in that case.  That causes tail to track the
named file in a way that accommodates renaming, removal and creation.

GNU coreutils online help: <https://www.gnu.org/software/coreutils/>
Report any translation bugs to <https://translationproject.org/team/>
Full documentation <https://www.gnu.org/software/coreutils/tail>
or available locally via: info '(coreutils) tail invocation'
"#;
const HEAD_VERSION: &[u8] = b"head (Novus OS nsh) 1.0\n";
const TAIL_VERSION: &[u8] = b"tail (Novus OS nsh) 1.0\n";

/* GNU long options (subset implemented by nsh; sleep-interval is accepted
 * and ignored for tail, matching GNU when --follow is absent). */
const HEAD_LONG: [(&[u8], u8); 9] = [
    (b"bytes", b'c'),
    (b"lines", b'n'),
    (b"-presume-input-pipe", b'p'),
    (b"quiet", b'q'),
    (b"silent", b'q'),
    (b"verbose", b'v'),
    (b"zero-terminated", b'z'),
    (b"help", b'h'),
    (b"version", b'V'),
];
const TAIL_LONG: [(&[u8], u8); 10] = [
    (b"bytes", b'c'),
    (b"lines", b'n'),
    (b"quiet", b'q'),
    (b"retry", b'R'),
    (b"silent", b'q'),
    (b"sleep-interval", b's'),
    (b"verbose", b'v'),
    (b"zero-terminated", b'z'),
    (b"help", b'h'),
    (b"version", b'V'),
];
/* Full GNU tail long-option table order, used only to format the candidate
 * list for an ambiguous prefix (`--=`, `--s`, ...).  Options nsh does not
 * implement (--follow/--pid/--retry/...) still belong in that diagnostic. */
const TAIL_AMBIG_LONG: [&[u8]; 15] = [
    b"bytes", b"follow", b"lines", b"max-unchanged-stats",
    b"-disable-inotify", b"pid", b"-presume-input-pipe", b"quiet",
    b"retry", b"silent", b"sleep-interval", b"verbose",
    b"zero-terminated", b"help", b"version",
];

fn head_tail_opts(cmd: &Cmd, name: &[u8], mode: &mut HTMode, out: &mut dyn Sink) -> Result<(u64, HeaderMode, u8), i32> {
    let tail = name == b"tail";
    let long_opts: &[(&[u8], u8)] = if tail { &TAIL_LONG } else { &HEAD_LONG };
    let mut mask = 0u64;
    let mut header = HeaderMode::Default;
    let mut delim = b'\n';
    let mut k = 1usize;
    while k < cmd.argc.min(64) {
        let a = cmd.argv[k];
        if a == b"--" {
            mask |= 1u64 << k;
            break;
        }
        if a.len() < 2 || a[0] != b'-' {
            k += 1;
            continue;
        }
        if a[1] == b'-' {
            let body = &a[2..];
            let (lname, inline) = match body.iter().position(|&c| c == b'=') {
                Some(p) => (&body[..p], Some(&body[p + 1..])),
                None => (body, None),
            };
            let mut hit: Option<(&[u8], u8)> = None;
            let mut nmatches = 0usize;
            for &(cand, flag) in long_opts.iter() {
                if cand == lname {
                    hit = Some((cand, flag));
                    nmatches = 1;
                    break;
                }
                if cand.starts_with(lname) {
                    hit = Some((cand, flag));
                    nmatches += 1;
                }
            }
            let (canon, flag) = match hit {
                Some(v) if nmatches == 1 => v,
                Some(_) => {
                    putb(out, name);
                    puts(out, ": option '");
                    putb(out, a);
                    puts(out, "' is ambiguous; possibilities:");
                    if tail {
                        for &cand in TAIL_AMBIG_LONG.iter() {
                            if cand.starts_with(lname) {
                                puts(out, " '--");
                                putb(out, cand);
                                puts(out, "'");
                            }
                        }
                    } else {
                        for &(cand, _) in long_opts.iter() {
                            if cand.starts_with(lname) {
                                puts(out, " '--");
                                putb(out, cand);
                                puts(out, "'");
                            }
                        }
                    }
                    puts(out, "\n");
                    ht_try(out, name);
                    return Err(1);
                }
                None => {
                    putb(out, name);
                    puts(out, ": unrecognized option '");
                    putb(out, a);
                    puts(out, "'\n");
                    ht_try(out, name);
                    return Err(1);
                }
            };
            if flag == b'h' || flag == b'V' {
                if inline.is_some() {
                    putb(out, name);
                    puts(out, ": option '--");
                    putb(out, canon);
                    puts(out, "' doesn't allow an argument\n");
                    ht_try(out, name);
                    return Err(1);
                }
                out.write(if flag == b'h' {
                    if tail { TAIL_HELP } else { HEAD_HELP }
                } else if tail { TAIL_VERSION } else { HEAD_VERSION });
                return Err(0);
            }
            if flag == b'c' || flag == b'n' || flag == b's' {
                let raw: &[u8];
                if let Some(v) = inline {
                    mask |= 1u64 << k;
                    raw = v;
                    k += 1;
                } else if k + 1 < cmd.argc {
                    mask |= 1u64 << k;
                    if k + 1 < 64 {
                        mask |= 1u64 << (k + 1);
                    }
                    raw = cmd.argv[k + 1];
                    k += 2;
                } else {
                    putb(out, name);
                    puts(out, ": option '--");
                    putb(out, canon);
                    puts(out, "' requires an argument\n");
                    ht_try(out, name);
                    return Err(1);
                }
                if flag != b's' {
                    ht_set_count(out, name, mode, tail, if flag == b'c' { b'c' } else { b'n' }, raw)?;
                }
                continue;
            }
            if inline.is_some() {
                putb(out, name);
                puts(out, ": option '--");
                putb(out, canon);
                puts(out, "' doesn't allow an argument\n");
                ht_try(out, name);
                return Err(1);
            }
            if flag == b'p' {
                /* GNU head's hidden ---presume-input-pipe test switch: input
                 * is already treated as a pipe, so accepting it is a no-op. */
            } else if flag == b'R' {
                /* --retry only makes sense with --follow; nsh follows no
                 * file, so GNU's ignored-option warning is the whole result. */
                puts(out, "tail: warning: --retry ignored; --retry is useful only when following\n");
            } else if flag == b'z' {
                delim = 0;
            } else {
                header = if flag == b'v' { HeaderMode::Verbose } else { HeaderMode::Quiet };
            }
            mask |= 1u64 << k;
            k += 1;
            continue;
        }
        /* Obsolete bare `-NUM` spelling. */
        if a[1].is_ascii_digit() {
            ht_set_count(out, name, mode, tail, b'n', &a[1..])?;
            mask |= 1u64 << k;
            k += 1;
            continue;
        }
        let mut i = 1usize;
        let mut consumed_next = false;
        while i < a.len() {
            match a[i] {
                b'q' => {
                    header = HeaderMode::Quiet;
                    i += 1;
                }
                b'v' => {
                    header = HeaderMode::Verbose;
                    i += 1;
                }
                b'z' => {
                    delim = 0;
                    i += 1;
                }
                unit @ (b'n' | b'c') => {
                    let raw = &a[i + 1..];
                    mask |= 1u64 << k;
                    if raw.is_empty() {
                        if k + 1 >= cmd.argc {
                            let msg = if unit == b'c' {
                                b"option requires an argument -- 'c'".as_slice()
                            } else {
                                b"option requires an argument -- 'n'".as_slice()
                            };
                            return Err(ht_usage_error(out, name, msg));
                        }
                        if k + 1 < 64 {
                            mask |= 1u64 << (k + 1);
                        }
                        ht_set_count(out, name, mode, tail, unit, cmd.argv[k + 1])?;
                        consumed_next = true;
                    } else {
                        ht_set_count(out, name, mode, tail, unit, raw)?;
                    }
                    break;
                }
                ch => {
                    let mut msg = [0u8; 32];
                    let pre = b"invalid option -- '";
                    msg[..pre.len()].copy_from_slice(pre);
                    msg[pre.len()] = ch;
                    msg[pre.len() + 1] = b'\'';
                    return Err(ht_usage_error(out, name, &msg[..pre.len() + 2]));
                }
            }
        }
        mask |= 1u64 << k;
        k += if consumed_next { 2 } else { 1 };
    }
    Ok((mask, header, delim))
}

fn cmd_head(shell: &mut Shell, cmd: &Cmd, stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut mode = HTMode::Lines(10);
    let (opt_mask, hmode, delim) = match head_tail_opts(cmd, b"head", &mut mode, out) {
        Ok(v) => v,
        Err(code) => return code,
    };
    let n_operands = (1..cmd.argc).filter(|&k| !arg_is_opt(opt_mask, k)).count();
    let mut hdr = Hdr {
        enabled: hmode == HeaderMode::Verbose
            || (hmode == HeaderMode::Default && n_operands > 1),
        started: false,
    };
    if n_operands == 0 {
        return head_run(shell, b"-", mode, stdin, &mut hdr, out, delim);
    }
    let mut status = 0;
    for k in 1..cmd.argc {
        if arg_is_opt(opt_mask, k) {
            continue;
        }
        /* "-" is the operand that names standard input, so `cat log | head -`
         * works instead of opening a file called "-". */
        status |= head_run(shell, cmd.argv[k], mode, stdin, &mut hdr, out, delim);
    }
    status
}

/// Run one `head` operand (`-` = standard input) in the mode the options asked
/// for, so the four ways of counting are written once instead of per operand.
fn head_run(shell: &Shell, path: &[u8], mode: HTMode, stdin: &mut Stdin, hdr: &mut Hdr, out: &mut dyn Sink, delim: u8) -> i32 {
    let file = path != b"-";
    match mode {
        HTMode::Lines(n) => {
            if file {
                head_file(shell, path, LineLimit::First(n), hdr, out, delim)
            } else {
                head_stream(stdin, LineLimit::First(n), hdr, out, delim)
            }
        }
        HTMode::LinesAllBut(n) => {
            if file {
                head_file(shell, path, LineLimit::AllBut(n), hdr, out, delim)
            } else {
                head_stream(stdin, LineLimit::AllBut(n), hdr, out, delim)
            }
        }
        HTMode::Bytes(n) => {
            if file {
                head_file_bytes(shell, path, ByteLimit::First(n), hdr, out)
            } else {
                head_stream_bytes(stdin, ByteLimit::First(n), hdr, out)
            }
        }
        HTMode::BytesAllBut(n) => {
            if file {
                head_file_bytes(shell, path, ByteLimit::AllBut(n), hdr, out)
            } else {
                head_stream_bytes(stdin, ByteLimit::AllBut(n), hdr, out)
            }
        }
        /* `+` is folded into the unsigned form while the options are parsed. */
        HTMode::LinesFrom(_) | HTMode::BytesFrom(_) => 0,
    }
}

/// GNU tail's obsolete `+N` first-argument syntax (`tail +2 FILE` /
/// `tail +2`).  It is only recognised when the rest of the command line has
/// no options and at most one file operand, optionally after `--`; any other
/// shape treats `+N` as a file name like GNU.
fn tail_legacy_plus(cmd: &Cmd) -> Option<(u64, bool, bool)> {
    if cmd.argc < 2 {
        return None;
    }
    let a = cmd.argv[1];
    if a.is_empty() || a[0] != b'+' {
        return None;
    }
    let bare = a.len() == 1;
    let mut n: u64 = 0;
    let mut overflow = false;
    let mut j = 1usize;
    while j < a.len() {
        let c = a[j];
        if c < b'0' || c > b'9' {
            return None;
        }
        if !overflow {
            match n.checked_mul(10).and_then(|v| v.checked_add((c - b'0') as u64)) {
                Some(v) => n = v,
                None => overflow = true,
            }
        }
        j += 1;
    }
    if bare {
        n = 0;
    }
    let mut dd_at: Option<usize> = None;
    let mut operands = 0usize;
    let mut k = 2usize;
    while k < cmd.argc {
        let b = cmd.argv[k];
        if dd_at.is_none() && b == b"--" {
            if k != 2 {
                return None;
            }
            dd_at = Some(k);
            k += 1;
            continue;
        }
        if dd_at.is_none() && b.len() >= 2 && b[0] == b'-' && b != b"-" {
            return None;
        }
        operands += 1;
        if operands > 1 {
            return None;
        }
        k += 1;
    }
    Some((n, overflow, bare))
}

/// GNU tail rejects the obsolete `-NUM` spelling unless it is the only option
/// on the command line and there is at most one operand (`tail -2 FILE`,
/// `tail -2 -- FILE`, `tail -2`).  Any other option or extra operand triggers
/// `option used in invalid context`; the diagnostic names the first digit.
fn tail_obsolete_context(cmd: &Cmd) -> Option<u8> {
    let mut obs_at: Option<usize> = None;
    let mut obs_digit = 0u8;
    let mut k = 1usize;
    while k < cmd.argc {
        let a = cmd.argv[k];
        if a == b"--" {
            break;
        }
        if a.len() >= 2 && a[0] == b'-' && a[1].is_ascii_digit()
            && a[1..].iter().all(|c| c.is_ascii_digit())
        {
            obs_at = Some(k);
            obs_digit = a[1];
            break;
        }
        /* Skip the argument of `-n`/`-c` (`tail -n -2 FILE` is a negative
         * last-lines count, not an obsolete `-NUM` option) and long options
         * that take a separate argument. */
        if a.len() >= 2 && a[0] == b'-' && a[1] == b'-' {
            if !a[2..].contains(&b'=') {
                let body = &a[2..];
                let takes_arg = b"lines".starts_with(body) || body.starts_with(b"lines")
                    || b"bytes".starts_with(body) || body.starts_with(b"bytes");
                if takes_arg {
                    k += 2;
                    continue;
                }
            }
            k += 1;
            continue;
        }
        if a.len() >= 2 && a[0] == b'-' && a[1] != b'-' {
            let mut i = 1usize;
            let mut consumes = false;
            while i < a.len() {
                if a[i] == b'n' || a[i] == b'c' {
                    if i + 1 == a.len() {
                        consumes = true;
                    }
                    break;
                }
                i += 1;
            }
            if consumes {
                k += 2;
                continue;
            }
        }
        k += 1;
    }
    let at = obs_at?;
    let mut ok = at == 1;
    let mut dd = false;
    let mut operands = 0usize;
    let mut j = 2usize;
    while ok && j < cmd.argc {
        let b = cmd.argv[j];
        if !dd && b == b"--" {
            if j != 2 {
                ok = false;
                break;
            }
            dd = true;
            j += 1;
            continue;
        }
        if !dd && b.len() >= 2 && b[0] == b'-' && b != b"-" {
            ok = false;
            break;
        }
        operands += 1;
        if operands > 1 {
            ok = false;
            break;
        }
        j += 1;
    }
    if ok { None } else { Some(obs_digit) }
}

fn cmd_tail(shell: &mut Shell, cmd: &Cmd, stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut mode = HTMode::Lines(10);
    if let Some(d) = tail_obsolete_context(cmd) {
        puts(out, "tail: option used in invalid context -- ");
        out.write(&[d]);
        out.write(b"\n");
        return 1;
    }
    if cmd.argc >= 2 {
        let a = cmd.argv[1];
        if a.len() >= 2 && a[0] == b'-' && a[1].is_ascii_digit()
            && a[1..].iter().all(|c| c.is_ascii_digit())
        {
            if let Err(HtNumErr::Overflow) = parse_ht_count(&a[1..]) {
                puts(out, "tail: invalid number: '");
                putb(out, a);
                puts(out, "': Numerical result out of range\n");
                return 1;
            }
        }
    }
    let legacy = tail_legacy_plus(cmd);
    if let Some((n, overflow, bare)) = legacy {
        if overflow {
            puts(out, "tail: invalid number: '");
            putb(out, cmd.argv[1]);
            puts(out, "': Numerical result out of range\n");
            return 1;
        }
        mode = if bare { HTMode::Lines(0) } else { HTMode::LinesFrom(n as usize) };
        let mut mask = 1u64 << 1;
        if cmd.argc >= 3 && cmd.argv[2] == b"--" {
            mask |= 1u64 << 2;
        }
        let n_operands = (1..cmd.argc).filter(|&k| !arg_is_opt(mask, k)).count();
        let mut hdr = Hdr {
            enabled: n_operands > 1,
            started: false,
        };
        if n_operands == 0 {
            return tail_run(shell, b"-", mode, stdin, &mut hdr, out, b'\n');
        }
        let mut status = 0;
        for k in 1..cmd.argc {
            if arg_is_opt(mask, k) {
                continue;
            }
            let r = tail_run(shell, cmd.argv[k], mode, stdin, &mut hdr, out, b'\n');
            if r == 2 {
                status |= 1;
                break;
            }
            status |= r;
        }
        return status;
    }
    let (opt_mask, hmode, delim) = match head_tail_opts(cmd, b"tail", &mut mode, out) {
        Ok(v) => v,
        Err(code) => return code,
    };
    let n_operands = (1..cmd.argc).filter(|&k| !arg_is_opt(opt_mask, k)).count();
    let mut hdr = Hdr {
        enabled: hmode == HeaderMode::Verbose
            || (hmode == HeaderMode::Default && n_operands > 1),
        started: false,
    };
    if n_operands == 0 {
        return tail_run(shell, b"-", mode, stdin, &mut hdr, out, delim);
    }
    let mut status = 0;
    for k in 1..cmd.argc {
        if arg_is_opt(opt_mask, k) {
            continue;
        }
        let r = tail_run(shell, cmd.argv[k], mode, stdin, &mut hdr, out, delim);
        if r == 2 {
            status |= 1;
            break;
        }
        status |= r;
    }
    status
}

fn tail_run(shell: &Shell, path: &[u8], mode: HTMode, stdin: &mut Stdin, hdr: &mut Hdr, out: &mut dyn Sink, delim: u8) -> i32 {
    let file = path != b"-";
    match mode {
        HTMode::Lines(n) => {
            if file {
                tail_file(shell, path, LineFrom::Last(n), hdr, out, delim)
            } else {
                tail_stream(stdin, LineFrom::Last(n), hdr, out, delim)
            }
        }
        HTMode::LinesFrom(n) => {
            if file {
                tail_file(shell, path, LineFrom::From(n), hdr, out, delim)
            } else {
                tail_stream(stdin, LineFrom::From(n), hdr, out, delim)
            }
        }
        HTMode::Bytes(n) => {
            if file {
                tail_file_bytes(shell, path, ByteFrom::Last(n), hdr, out)
            } else {
                tail_stream_bytes(stdin, ByteFrom::Last(n), hdr, out)
            }
        }
        HTMode::BytesFrom(n) => {
            if file {
                tail_file_bytes(shell, path, ByteFrom::From(n), hdr, out)
            } else {
                tail_stream_bytes(stdin, ByteFrom::From(n), hdr, out)
            }
        }
        /* `-` is folded into the unsigned form while the options are parsed. */
        HTMode::LinesAllBut(_) | HTMode::BytesAllBut(_) => 0,
    }
}

/// The last `lines` lines of whatever is on standard input, or everything from
/// line `n` on: a pipeline stage hands over an open file, which is scanned in
/// place. Only a memory stream (`< file` too small to spill, or no scratch
/// space) is materialised, and then it is at most SPILL_RAM.
fn tail_stream(stdin: &mut Stdin, from: LineFrom, hdr: &mut Hdr, out: &mut dyn Sink, delim: u8) -> i32 {
    hdr_emit(hdr, out, b"-");
    if let Some(fd) = stdin.fd() {
        return tail_fd(fd, from, out, delim);
    }
    let mut buf = [0u8; super::SPILL_RAM];
    let n = slurp(stdin, &mut buf);
    let data = &buf[..n];
    let start = match from {
        LineFrom::Last(lines) => tail_start(data, lines, delim),
        LineFrom::From(line) => line_start(data, line, delim),
    };
    out.write(&data[start..]);
    0
}

/* Guard against a pathological or cyclic tree; the apps' stack is up to
 * 4 MiB (NUC_STACK_MAX), so this is far above anything real. */
const TREE_MAX_DEPTH: usize = 64;

struct TreeOpts {
    all: bool,
    dirs_only: bool,
    max_depth: usize,
}

fn tree_walk(shell: &Shell, ap: &str, path: &[u8], depth: usize, opts: &TreeOpts, out: &mut dyn Sink, status: &mut i32) {
    // Indentation.
    for _ in 0..depth {
        puts(out, "  ");
    }
    putb(out, if depth == 0 { path } else {
        let mut i = path.len();
        while i > 0 && path[i - 1] != b'/' {
            i -= 1;
        }
        &path[i..]
    });
    putc(out, b'\n');
    if depth >= TREE_MAX_DEPTH {
        for _ in 0..=depth {
            puts(out, "  ");
        }
        puts(out, "... depth limit\n");
        *status = 1;
        return;
    }
    let Some(st) = fs::stat(ap) else {
        dir_error(out, "tree", path, "cannot stat");
        *status = 1;
        return;
    };
    if st.mode != fs::MODE_DIR {
        return;
    }
    if depth >= opts.max_depth {
        return;
    }
    let mut index = 0usize;
    loop {
        let e = match dir_entry_at(ap, index) {
            DirPick::Entry(e) => e,
            DirPick::End => break,
            DirPick::Unopenable => {
                dir_error(out, "tree", path, "cannot open directory");
                *status = 1;
                return;
            }
            DirPick::Unreadable => {
                dir_error(out, "tree", path, "cannot read directory");
                *status = 1;
                return;
            }
        };
        let nm = e.name();
        if is_dot_entry(nm) {
            index += 1;
            continue;
        }
        if !opts.all && nm.starts_with('.') {
            index += 1;
            continue;
        }
        if opts.dirs_only && e.mode != fs::MODE_DIR {
            index += 1;
            continue;
        }
        let mut child = [0u8; PATH_MAX];
        let cl = join_path(path, nm.as_bytes(), &mut child);
        let mut cab = [0u8; PATH_MAX];
        let cn = shell.abs_path(&child[..cl], &mut cab);
        let cap = to_str(&cab[..cn]);
        tree_walk(shell, cap, &child[..cl], depth + 1, opts, out, status);
        index += 1;
    }
}

const TREE_USAGE: &[u8] = b"tree: usage: tree [-ad] [-L level] [directory]\n";
const TREE_HELP: &[u8] = b"Usage: tree [OPTION]... [DIR]\nList the contents of a directory tree.\n\n  -a        show hidden files\n  -d        list directories only\n  -L LEVEL  descend at most LEVEL directory levels\n";

fn cmd_tree(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut opts = TreeOpts { all: false, dirs_only: false, max_depth: TREE_MAX_DEPTH };
    let mut target: Option<&[u8]> = None;
    let mut opts_done = false;
    let mut k = 1usize;
    while k < cmd.argc {
        let a = cmd.argv[k];
        if !opts_done && a == b"--" {
            opts_done = true;
            k += 1;
            continue;
        }
        if !opts_done && a == b"--help" {
            out.write(TREE_HELP);
            return 0;
        }
        if !opts_done && a.len() > 1 && a[0] == b'-' && a != b"-" {
            if a.len() > 2 && a[1] == b'-' {
                puts(out, "tree: --: invalid option\n");
                out.write(TREE_USAGE);
                return 2;
            }
            let mut j = 1usize;
            while j < a.len() {
                match a[j] {
                    b'a' => opts.all = true,
                    b'd' => opts.dirs_only = true,
                    b'L' => {
                        let val: &[u8] = if j + 1 < a.len() {
                            &a[j + 1..]
                        } else if k + 1 < cmd.argc {
                            k += 1;
                            cmd.argv[k]
                        } else {
                            puts(out, "tree: option requires an argument -- 'L'\n");
                            out.write(TREE_USAGE);
                            return 2;
                        };
                        if val.is_empty() {
                            puts(out, "tree: invalid level '\n");
                            out.write(TREE_USAGE);
                            return 2;
                        }
                        let mut n = 0usize;
                        let mut ok = true;
                        for &c in val {
                            if c.is_ascii_digit() {
                                n = n.saturating_mul(10).saturating_add((c - b'0') as usize);
                            } else {
                                ok = false;
                                break;
                            }
                        }
                        if !ok {
                            puts(out, "tree: invalid level '");
                            putb(out, val);
                            puts(out, "'\n");
                            out.write(TREE_USAGE);
                            return 2;
                        }
                        opts.max_depth = n;
                        j = a.len();
                        continue;
                    }
                    _ => {
                        puts(out, "tree: invalid option -- '");
                        putc(out, a[j]);
                        puts(out, "'\n");
                        out.write(TREE_USAGE);
                        return 2;
                    }
                }
                j += 1;
            }
            k += 1;
            continue;
        }
        if target.is_none() {
            target = Some(a);
        }
        k += 1;
    }
    let target = target.unwrap_or(b".");
    if target.is_empty() {
        /* Keep the empty operand out of abs_path so it fails as a path
         * error instead of walking the current directory. */
        let mut status = 0;
        tree_walk(shell, "", target, 0, &opts, out, &mut status);
        return status;
    }
    let mut abs = [0u8; PATH_MAX];
    let n = shell.abs_path(target, &mut abs);
    let ap = to_str(&abs[..n]);
    let mut status = 0;
    tree_walk(shell, ap, target, 0, &opts, out, &mut status);
    status
}

/// Print one shell word in POSIX single-quote form, escaping embedded single
/// quotes as `'\''` so the output of `alias`/`command -v` can be pasted back.
fn alias_put_quoted(out: &mut dyn Sink, val: &[u8]) {
    putc(out, b'\'');
    for &b in val {
        if b == b'\'' {
            puts(out, "'\\''");
        } else {
            putc(out, b);
        }
    }
    putc(out, b'\'');
}

fn cmd_alias(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    /* `alias -p` is the portable spelling for "list every alias" (POSIX
     * reserves the option); it used to be looked up as an alias named "-p"
     * and reported "not found". And an unknown name now exits 1 like bash
     * does, so `alias foo || ...` can tell the difference between found and
     * not. */
    let mut has_operand = false;
    let mut opts_done = false;
    for k in 1..cmd.argc {
        let a = cmd.argv[k];
        if !opts_done && a == b"--" {
            opts_done = true;
            continue;
        }
        if !opts_done && a.len() > 1 && a[0] == b'-' && a != b"-" && !a.contains(&b'=') {
            if a.len() > 2 && a[1] == b'-' {
                puts(out, "alias: --: invalid option\n");
                puts(out, "alias: usage: alias [-p] [name[=value] ... ]\n");
                return 2;
            }
            for &f in &a[1..] {
                if f != b'p' {
                    puts(out, "alias: -");
                    putc(out, f);
                    puts(out, ": invalid option\n");
                    puts(out, "alias: usage: alias [-p] [name[=value] ... ]\n");
                    return 2;
                }
            }
            continue;
        } else {
            has_operand = true;
        }
    }
    let list_all = !has_operand;
    let mut status = 0;
    let mut skip_opts = true;
    for k in 1..cmd.argc {
        let a = cmd.argv[k];
        if skip_opts && a == b"--" {
            skip_opts = false;
            continue;
        }
        if skip_opts && a.len() > 1 && a[0] == b'-' && a != b"-" && a.iter().skip(1).all(|&c| c == b'p') {
            continue;
        }
        skip_opts = false;
        let mut eq = None;
        for (i, &b) in a.iter().enumerate() {
            if b == b'=' {
                eq = Some(i);
                break;
            }
        }
        match eq {
            Some(p) if p > 0 => {
                /* Validate the name instead of storing it blindly: the alias
                 * table holds 16-byte names, so a longer one was cut short
                 * and the alias could never be called by the name that was
                 * typed; a `/` in the name is refused by bash too, and an
                 * empty name (`alias =y`) used to be accepted silently. */
                let name = &a[..p];
                if name.contains(&b'/') {
                    puts(out, "alias: ");
                    putb(out, name);
                    puts(out, ": invalid alias name\n");
                    status = 1;
                } else if name.len() > 16 {
                    puts(out, "alias: ");
                    putb(out, name);
                    puts(out, ": name too long (max 16 bytes)\n");
                    status = 1;
                } else {
                    shell.set_alias(name, &a[p + 1..]);
                }
            }
            Some(_) => {
                puts(out, "alias: ");
                putb(out, a);
                puts(out, ": invalid alias name\n");
                status = 1;
            }
            None => match shell.get_alias(a) {
                Some(val) => {
                    /* bash/POSIX re-inputtable form: `alias name='value'`.
                     * The bare `name='value'` used to be printed, which is an
                     * assignment rather than an alias command and would set a
                     * variable if pasted back into the shell. */
                    puts(out, "alias ");
                    putb(out, a);
                    putc(out, b'=');
                    alias_put_quoted(out, val);
                    putc(out, b'\n');
                }
                None => {
                    puts(out, "alias: ");
                    putb(out, a);
                    puts(out, ": not found\n");
                    status = 1;
                }
            },
        }
    }
    if list_all {
        for a in shell.aliases.iter() {
            if a.nlen == 0 {
                continue;
            }
            puts(out, "alias ");
            putb(out, &a.name[..a.nlen]);
            putc(out, b'=');
            alias_put_quoted(out, &a.val[..a.vlen]);
            putc(out, b'\n');
        }
    }
    status
}

/// `unalias [-a] name...`. `alias` could define new names but nothing could
/// take one away again: a typo'd alias stayed in the table for the whole
/// session and there was no way to get the builtin back, because alias
/// expansion runs before the builtin lookup. `unalias name` removes one
/// entry (status 1, message on an unknown name, as in bash) and `-a` clears
/// the whole table.
fn cmd_unalias(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    if cmd.argc < 2 {
        puts(out, "unalias: usage: unalias [-a] name [name ...]\n");
        return 2;
    }
    let mut status = 0;
    let mut k = 1usize;
    let mut opts_done = false;
    while k < cmd.argc {
        let a = cmd.argv[k];
        if !opts_done && a == b"--" {
            opts_done = true;
            k += 1;
            continue;
        }
        if !opts_done && a.len() > 1 && a[0] == b'-' && a != b"-" {
            if a.len() > 2 && a[1] == b'-' {
                puts(out, "unalias: --: invalid option\n");
                puts(out, "unalias: usage: unalias [-a] name [name ...]\n");
                return 2;
            }
            for &f in &a[1..] {
                match f {
                    b'a' => {
                        shell.clear_aliases();
                        return 0;
                    }
                    _ => {
                        puts(out, "unalias: -");
                        putc(out, f);
                        puts(out, ": invalid option\n");
                        puts(out, "unalias: usage: unalias [-a] name [name ...]\n");
                        return 2;
                    }
                }
            }
        }
        if !shell.del_alias(a) {
            puts(out, "unalias: ");
            putb(out, a);
            puts(out, ": not found\n");
            status = 1;
        }
        k += 1;
    }
    status
}

/// Run a Nuomi (糯米) script. The interpreter lives in [`crate::nuomi`]; this
/// builtin only exists so the language is reachable as `nuomi script.nuomi`.
fn cmd_nuomi(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    crate::nuomi::command(shell, cmd, out)
}

fn put_pad(out: &mut dyn Sink, s: &str, width: usize) {
    puts(out, s);
    let mut n = s.len();
    while n < width {
        putc(out, b' ');
        n += 1;
    }
}

/// One size for `df`, padded to `width`: "7.8M", "512K", "900B". The system
/// volume is 8 MiB, where whole megabytes would show "7M" and hide most of the
/// answer, so M and G carry one decimal.
fn put_space(out: &mut dyn Sink, bytes: u64, width: usize) {
    let mut text = [0u8; 12];
    let mut n = 0usize;
    let (unit, den, dec) = if bytes >= 1u64 << 30 {
        (b'G', 1u64 << 30, true)
    } else if bytes >= 1u64 << 20 {
        (b'M', 1u64 << 20, true)
    } else if bytes >= 1u64 << 10 {
        (b'K', 1u64 << 10, false)
    } else {
        (b'B', 1u64, false)
    };
    let whole = bytes / den;
    let mut digits = [0u8; 20];
    let mut dn = 0usize;
    let mut v = whole;
    loop {
        digits[dn] = b'0' + (v % 10) as u8;
        v /= 10;
        dn += 1;
        if v == 0 {
            break;
        }
    }
    while dn > 0 {
        dn -= 1;
        text[n] = digits[dn];
        n += 1;
    }
    if dec {
        let tenths = (bytes % den) * 10 / den;
        text[n] = b'.';
        n += 1;
        text[n] = b'0' + tenths as u8;
        n += 1;
    }
    text[n] = unit;
    n += 1;
    put_pad(out, core::str::from_utf8(&text[..n]).unwrap_or("?"), width);
}

/// `df`: how much room each volume has left. The kernel had no way to ask for
/// it at all - `df` simply did not exist - so a full (or nearly full) disk was
/// first visible as a failed write, with no command to explain it.
///
/// With no operand the root and every active mount are listed, each answering
/// for its own back end. With operands each path reports the volume it lives
/// on, so `df /disk0` answers about disk0 and a typo says so instead of
/// silently reporting the root disk.
const DF_HELP: &[u8] = br#"Usage: df [OPTION]... [FILE]...
Show information about the file system on which each FILE resides,
or all file systems by default.

Mandatory arguments to long options are mandatory for short options too.
  -a, --all             include pseudo, duplicate, inaccessible file systems
  -B, --block-size=SIZE  scale sizes by SIZE before printing them; e.g.,
                           '-BM' prints sizes in units of 1,048,576 bytes;
                           see SIZE format below
  -h, --human-readable  print sizes in powers of 1024 (e.g., 1023M)
  -H, --si              print sizes in powers of 1000 (e.g., 1.1G)
  -i, --inodes          list inode information instead of block usage
  -k                    like --block-size=1K
  -l, --local           limit listing to local file systems
      --no-sync         do not invoke sync before getting usage info (default)
      --output[=FIELD_LIST]  use the output format defined by FIELD_LIST,
                               or print all fields if FIELD_LIST is omitted.
  -P, --portability     use the POSIX output format
      --sync            invoke sync before getting usage info
      --total           elide all entries insignificant to available space,
                          and produce a grand total
  -t, --type=TYPE       limit listing to file systems of type TYPE
  -T, --print-type      print file system type
  -x, --exclude-type=TYPE   limit listing to file systems not of type TYPE
  -v                    (ignored)
      --help     display this help and exit
      --version  output version information and exit

Display values are in units of the first available SIZE from --block-size,
and the DF_BLOCK_SIZE, BLOCK_SIZE and BLOCKSIZE environment variables.
Otherwise, units default to 1024 bytes (or 512 if POSIXLY_CORRECT is set).

The SIZE argument is an integer and optional unit (example: 10K is 10*1024).
Units are K,M,G,T,P,E,Z,Y (powers of 1024) or KB,MB,... (powers of 1000).
Binary prefixes can be used, too: KiB=K, MiB=M, and so on.

FIELD_LIST is a comma-separated list of columns to be included.  Valid
field names are: 'source', 'fstype', 'itotal', 'iused', 'iavail', 'ipcent',
'size', 'used', 'avail', 'pcent', 'file' and 'target' (see info page).

GNU coreutils online help: <https://www.gnu.org/software/coreutils/>
Report any translation bugs to <https://translationproject.org/team/>
Full documentation <https://www.gnu.org/software/coreutils/df>
or available locally via: info '(coreutils) df invocation'
"#;

fn cmd_df(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut status = 0i32;
    let mut operands: [&[u8]; MAX_ARGS] = [&[]; MAX_ARGS];
    let mut nops = 0usize;
    let mut end_opts = false;
    let opts_tbl: [&[u8]; 16] = [
        b"all", b"block-size", b"inodes", b"human-readable", b"si", b"local",
        b"output", b"portability", b"print-type", b"sync", b"no-sync",
        b"total", b"type", b"exclude-type", b"help", b"version",
    ];
    let mut i = 1usize;
    while i < cmd.argc {
        let raw = cmd.argv[i];
        if !end_opts && raw == b"--" {
            end_opts = true;
            i += 1;
            continue;
        }
        if !end_opts && raw.len() > 1 && raw[0] == b'-' {
            if raw.len() > 2 && raw[0] == b'-' && raw[1] == b'-' {
                let body = &raw[2..];
                let eq_at = body.iter().position(|&c| c == b'=');
                let key: &[u8] = match eq_at { Some(q) => &body[..q], None => body };
                let val_part: Option<&[u8]> = match eq_at { Some(q) => Some(&body[q + 1..]), None => None };
                let (idx, count) = long_resolve_table(key, &opts_tbl);
                if count == 0 {
                    puts(out, "df: unrecognized option '");
                    out.write(raw);
                    puts(out, "'\nTry 'df --help' for more information.\n");
                    return 1;
                }
                if count > 1 {
                    long_ambig_msg("df", raw, key, &opts_tbl, out);
                    return 1;
                }
                let name = opts_tbl[idx];
                let need_arg = name == b"block-size" || name == b"output"
                    || name == b"type" || name == b"exclude-type";
                if eq_at.is_some() && !need_arg {
                    puts(out, "df: option '--");
                    putb(out, name);
                    puts(out, "' doesn't allow an argument\nTry 'df --help' for more information.\n");
                    return 1;
                }
                if need_arg && val_part.is_none() {
                    if i + 1 < cmd.argc {
                        i += 1;
                    } else {
                        puts(out, "df: option '--");
                        putb(out, name);
                        puts(out, "' requires an argument\nTry 'df --help' for more information.\n");
                        return 1;
                    }
                }
                if name == b"help" {
                    out.write(DF_HELP);
                    return 0;
                }
                if name == b"version" {
                    puts(out, "df (Novus OS nsh) 1.0\n");
                    return 0;
                }
                i += 1;
                continue;
            }
            let mut j = 1usize;
            while j < raw.len() {
                let c = raw[j];
                match c {
                    b'a' | b'h' | b'H' | b'i' | b'k' | b'l' | b'm' | b'P' | b'T' => {
                        j += 1;
                    }
                    b'B' | b't' | b'x' => {
                        if j + 1 < raw.len() {
                            j = raw.len();
                        } else if i + 1 < cmd.argc {
                            i += 1;
                            j = raw.len();
                        } else {
                            puts(out, "df: option requires an argument -- '");
                            putc(out, c);
                            puts(out, "'\nTry 'df --help' for more information.\n");
                            return 1;
                        }
                    }
                    _ => {
                        puts(out, "df: invalid option -- '");
                        putc(out, c);
                        puts(out, "'\nTry 'df --help' for more information.\n");
                        return 1;
                    }
                }
            }
            i += 1;
            continue;
        }
        if nops < MAX_ARGS {
            operands[nops] = raw;
            nops += 1;
        }
        i += 1;
    }

    if nops > 0 {
        for oi in 0..nops {
            let raw = operands[oi];
            if raw.is_empty() {
                puts(out, "df: : No such file or directory\n");
                status = 1;
                continue;
            }
            let mut abs = [0u8; PATH_MAX];
            let n = shell.abs_path(raw, &mut abs);
            if n == 0 {
                puts(out, "df: path too long\n");
                status = 1;
                continue;
            }
            let path = to_str(&abs[..n]);
            match fs::space(path) {
                Some(s) => {
                    put_pad(out, s.fstype(), 10);
                    put_space(out, s.total, 8);
                    put_space(out, s.total.saturating_sub(s.free), 8);
                    put_space(out, s.free, 8);
                    puts(out, path);
                    putc(out, b'\n');
                }
                None => {
                    puts(out, "df: ");
                    puts(out, path);
                    puts(out, ": no space info\n");
                    status = 1;
                }
            }
        }
        return status;
    }

    puts(out, "FSTYPE      SIZE    USED   AVAIL  MOUNTED ON\n");
    let mut rows = 0i32;
    let root = fs::space("/");
    if let Some(s) = root {
        put_pad(out, s.fstype(), 10);
        put_space(out, s.total, 8);
        put_space(out, s.total.saturating_sub(s.free), 8);
        put_space(out, s.free, 8);
        puts(out, "/\n");
        rows += 1;
    }
    let mut table = [fs::MountInfo::zeroed(); fs::MOUNT_MAX];
    let n = fs::mounts(&mut table);
    if n > 0 {
        for i in 0..n as usize {
            let m = &table[i];
            if m.active == 0 || m.path() == "/" {
                continue;
            }
            match fs::space(m.path()) {
                Some(s) => {
                    put_pad(out, s.fstype(), 10);
                    put_space(out, s.total, 8);
                    put_space(out, s.total.saturating_sub(s.free), 8);
                    put_space(out, s.free, 8);
                    puts(out, m.path());
                    putc(out, b'\n');
                    rows += 1;
                }
                None => {
                    put_pad(out, m.fstype(), 10);
                    put_pad(out, "-", 8);
                    put_pad(out, "-", 8);
                    put_pad(out, "-", 8);
                    puts(out, m.path());
                    puts(out, "  (no space info)\n");
                    rows += 1;
                }
            }
        }
    }
    if rows == 0 {
        puts(out, "df: no volume to report\n");
        return 1;
    }
    status
}

/// Options for `du`: `-a` list files, `-s` only each operand, `-c` grand
/// total, `-b` apparent bytes, `-k`/default 1 KiB blocks, `-h` human units.
#[derive(Clone, Copy)]
struct DuOpts {
    all: bool,
    summary: bool,
    total: bool,
    human: bool,
    bytes: bool,
    max_depth: usize,
}

/* Each file occupies at least one 1 KiB block in the block-counting modes,
 * matching how `du` accounts disk usage per inode; `-b` reports apparent
 * bytes instead. Both totals travel together so a directory sums the same
 * units its children print. */
fn du_print(out: &mut dyn Sink, bytes: u64, blocks: u64, path: &[u8], opts: DuOpts) {
    if opts.human {
        put_size(out, blocks.saturating_mul(1024), true);
    } else if opts.bytes {
        put_dec(out, bytes);
    } else {
        put_dec(out, blocks);
    }
    putc(out, b'\t');
    out.write(path);
    putc(out, b'\n');
}

fn du_blocks(bytes: u64) -> u64 {
    if bytes == 0 { 0 } else { (bytes + 1023) / 1024 }
}

/// Sum a tree without keeping descriptors open across recursion (same
/// one-entry-at-a-time walk as find/tree). Directories have no bytes of their
/// own in this VFS, so only regular files contribute.
fn du_walk(path: &[u8], disp: &[u8], opts: DuOpts, depth: usize, root: bool,
           out: &mut dyn Sink, status: &mut i32) -> (u64, u64) {
    let Some(st) = fs::stat(to_str(path)) else {
        puts(out, "du: cannot access '");
        out.write(disp);
        puts(out, "': No such file or directory\n");
        *status = 1;
        return (0, 0);
    };
    if st.mode != fs::MODE_DIR {
        let sz = st.size as u64;
        let bl = du_blocks(sz);
        if root || (opts.all && !opts.summary && depth <= opts.max_depth) {
            du_print(out, sz, bl, disp, opts);
        }
        return (sz, bl);
    }
    let mut total = 0u64;
    let mut total_blocks = 0u64;
    let mut index = 0usize;
    loop {
        let entry = match dir_entry_at(to_str(path), index) {
            DirPick::Entry(e) => e,
            DirPick::End => break,
            DirPick::Unopenable | DirPick::Unreadable => {
                puts(out, "du: cannot read directory ");
                out.write(disp);
                putc(out, b'\n');
                *status = 1;
                break;
            }
        };
        index += 1;
        let name = &entry.name[..entry.name_len];
        if name.is_empty() || name == b"." || name == b".." {
            continue;
        }
        let mut cpath = [0u8; PATH_MAX];
        let mut cdisp = [0u8; PATH_MAX];
        let cl = join_path(path, name, &mut cpath);
        let dl = join_path(disp, name, &mut cdisp);
        if cl >= PATH_MAX - 1 || dl >= PATH_MAX - 1 {
            puts(out, "du: path too long under ");
            out.write(disp);
            putc(out, b'\n');
            *status = 1;
            continue;
        }
        if entry.mode == fs::MODE_DIR {
            let (b, u) = du_walk(&cpath[..cl], &cdisp[..dl], opts, depth + 1, false, out, status);
            total += b;
            total_blocks += u;
        } else {
            match fs::stat(to_str(&cpath[..cl])) {
                Some(cs) => {
                    let sz = cs.size as u64;
                    let bl = du_blocks(sz);
                    total += sz;
                    total_blocks += bl;
                    if opts.all && !opts.summary && depth + 1 <= opts.max_depth {
                        du_print(out, sz, bl, &cdisp[..dl], opts);
                    }
                }
                None => {
                    puts(out, "du: cannot access '");
                    out.write(&cdisp[..dl]);
                    puts(out, "': No such file or directory\n");
                    *status = 1;
                }
            }
        }
    }
    if root || (!opts.summary && depth <= opts.max_depth) {
        du_print(out, total, total_blocks, disp, opts);
    }
    (total, total_blocks)
}

const DU_HELP: &[u8] = br#"Usage: du [OPTION]... [FILE]...
  or:  du [OPTION]... --files0-from=F
Summarize disk usage of the set of FILEs, recursively for directories.

Mandatory arguments to long options are mandatory for short options too.
  -0, --null            end each output line with NUL, not newline
  -a, --all             write counts for all files, not just directories
      --apparent-size   print apparent sizes, rather than disk usage; although
                          the apparent size is usually smaller, it may be
                          larger due to holes in ('sparse') files, internal
                          fragmentation, indirect blocks, and the like
  -B, --block-size=SIZE  scale sizes by SIZE before printing them; e.g.,
                           '-BM' prints sizes in units of 1,048,576 bytes;
                           see SIZE format below
  -b, --bytes           equivalent to '--apparent-size --block-size=1'
  -c, --total           produce a grand total
  -D, --dereference-args  dereference only symlinks that are listed on the
                          command line
  -d, --max-depth=N     print the total for a directory (or file, with --all)
                          only if it is N or fewer levels below the command
                          line argument;  --max-depth=0 is the same as
                          --summarize
      --files0-from=F   summarize disk usage of the
                          NUL-terminated file names specified in file F;
                          if F is -, then read names from standard input
  -H                    equivalent to --dereference-args (-D)
  -h, --human-readable  print sizes in human readable format (e.g., 1K 234M 2G)
      --inodes          list inode usage information instead of block usage
  -k                    like --block-size=1K
  -L, --dereference     dereference all symbolic links
  -l, --count-links     count sizes many times if hard linked
  -m                    like --block-size=1M
  -P, --no-dereference  don't follow any symbolic links (this is the default)
  -S, --separate-dirs   for directories do not include size of subdirectories
      --si              like -h, but use powers of 1000 not 1024
  -s, --summarize       display only a total for each argument
  -t, --threshold=SIZE  exclude entries smaller than SIZE if positive,
                          or entries greater than SIZE if negative
      --time            show time of the last modification of any file in the
                          directory, or any of its subdirectories
      --time=WORD       show time as WORD instead of modification time:
                          atime, access, use, ctime or status
      --time-style=STYLE  show times using STYLE, which can be:
                            full-iso, long-iso, iso, or +FORMAT;
                            FORMAT is interpreted like in 'date'
  -X, --exclude-from=FILE  exclude files that match any pattern in FILE
      --exclude=PATTERN    exclude files that match PATTERN
  -x, --one-file-system    skip directories on different file systems
      --help     display this help and exit
      --version  output version information and exit

Display values are in units of the first available SIZE from --block-size,
and the DU_BLOCK_SIZE, BLOCK_SIZE and BLOCKSIZE environment variables.
Otherwise, units default to 1024 bytes (or 512 if POSIXLY_CORRECT is set).

The SIZE argument is an integer and optional unit (example: 10K is 10*1024).
Units are K,M,G,T,P,E,Z,Y (powers of 1024) or KB,MB,... (powers of 1000).
Binary prefixes can be used, too: KiB=K, MiB=M, and so on.

GNU coreutils online help: <https://www.gnu.org/software/coreutils/>
Report any translation bugs to <https://translationproject.org/team/>
Full documentation <https://www.gnu.org/software/coreutils/du>
or available locally via: info '(coreutils) du invocation'
"#;

fn cmd_du(shell: &mut Shell, cmd: &Cmd, _: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut opts = DuOpts { all: false, summary: false, total: false, human: false, bytes: false, max_depth: usize::MAX };
    let mut operands = 0usize;
    let mut status = 0i32;
    let mut grand = 0u64;
    let mut grand_blocks = 0u64;
    let mut end_opts = false;
    if cmd.argc > 1 {
        let opts_tbl: [&[u8]; 25] = [
            b"all", b"apparent-size", b"block-size", b"bytes", b"count-links",
            b"dereference", b"dereference-args", b"exclude", b"exclude-from",
            b"files0-from", b"human-readable", b"inodes", b"si", b"max-depth",
            b"null", b"no-dereference", b"one-file-system", b"separate-dirs",
            b"summarize", b"total", b"threshold", b"time", b"time-style",
            b"help", b"version",
        ];
        let mut i = 1usize;
        while i < cmd.argc {
            let raw = cmd.argv[i];
            if !end_opts && raw == b"--" {
                end_opts = true;
                i += 1;
                continue;
            }
            if !end_opts && raw.len() > 1 && raw[0] == b'-' {
                if raw.len() > 2 && raw[0] == b'-' && raw[1] == b'-' {
                    let body = &raw[2..];
                    let eq_at = body.iter().position(|&c| c == b'=');
                    let key: &[u8] = match eq_at { Some(q) => &body[..q], None => body };
                    let val_part: Option<&[u8]> = match eq_at { Some(q) => Some(&body[q + 1..]), None => None };
                    let (idx, count) = long_resolve_table(key, &opts_tbl);
                    if count == 0 {
                        puts(out, "du: unrecognized option '");
                        out.write(raw);
                        puts(out, "'\nTry 'du --help' for more information.\n");
                        return 1;
                    }
                    if count > 1 {
                        long_ambig_msg("du", raw, key, &opts_tbl, out);
                        return 1;
                    }
                    let name = opts_tbl[idx];
                    let need_arg = name == b"block-size" || name == b"exclude"
                        || name == b"exclude-from" || name == b"files0-from"
                        || name == b"max-depth" || name == b"threshold"
                        || name == b"time-style";
                    let opt_arg = name == b"time";
                    if eq_at.is_some() && !need_arg && !opt_arg {
                        puts(out, "du: option '--");
                        putb(out, name);
                        puts(out, "' doesn't allow an argument\nTry 'du --help' for more information.\n");
                        return 1;
                    }
                    let mut arg_val: Option<&[u8]> = val_part;
                    if need_arg {
                        if arg_val.is_none() {
                            if i + 1 < cmd.argc {
                                i += 1;
                                arg_val = Some(cmd.argv[i]);
                            } else {
                                puts(out, "du: option '--");
                                putb(out, name);
                                puts(out, "' requires an argument\nTry 'du --help' for more information.\n");
                                return 1;
                            }
                        }
                    }
                    if name == b"max-depth" {
                        let val = arg_val.unwrap_or(b"");
                        let mut n = 0usize;
                        let mut ok = !val.is_empty();
                        for &c in val {
                            if c.is_ascii_digit() {
                                n = n.saturating_mul(10).saturating_add((c - b'0') as usize);
                            } else {
                                ok = false;
                                break;
                            }
                        }
                        if !ok {
                            puts(out, "du: invalid maximum depth '");
                            out.write(val);
                            puts(out, "'\nTry 'du --help' for more information.\n");
                            return 1;
                        }
                        opts.max_depth = n;
                    }
                    if name == b"help" {
                        out.write(DU_HELP);
                        return 0;
                    } else if name == b"version" {
                        puts(out, "du (Novus OS nsh) 1.0\n");
                        return 0;
                    } else if name == b"all" {
                        opts.all = true;
                    } else if name == b"summarize" {
                        opts.summary = true;
                    } else if name == b"total" {
                        opts.total = true;
                    } else if name == b"human-readable" || name == b"si" {
                        opts.human = true;
                    } else if name == b"bytes" || name == b"apparent-size" {
                        opts.bytes = true;
                    }
                    i += 1;
                    continue;
                }
                let mut j = 1usize;
                while j < raw.len() {
                    let c = raw[j];
                    match c {
                        b'a' => opts.all = true,
                        b's' => opts.summary = true,
                        b'c' => opts.total = true,
                        b'h' => opts.human = true,
                        b'b' => opts.bytes = true,
                        b'k' => {}
                        b'd' => {
                            let val: &[u8] = if j + 1 < raw.len() {
                                &raw[j + 1..]
                            } else if i + 1 < cmd.argc {
                                i += 1;
                                cmd.argv[i]
                            } else {
                                puts(out, "du: option requires an argument -- 'd'\nTry 'du --help' for more information.\n");
                                return 1;
                            };
                            let mut n = 0usize;
                            let mut ok = !val.is_empty();
                            for &ch in val {
                                if ch.is_ascii_digit() {
                                    n = n.saturating_mul(10).saturating_add((ch - b'0') as usize);
                                } else {
                                    ok = false;
                                    break;
                                }
                            }
                            if !ok {
                                puts(out, "du: invalid maximum depth '");
                                out.write(val);
                                puts(out, "'\nTry 'du --help' for more information.\n");
                                return 1;
                            }
                            opts.max_depth = n;
                            j = raw.len();
                            continue;
                        }
                        _ => {
                            puts(out, "du: invalid option -- '");
                            putc(out, c);
                            puts(out, "'\nTry 'du --help' for more information.\n");
                            return 1;
                        }
                    }
                    j += 1;
                }
                i += 1;
                continue;
            }
            operands += 1;
            let mut abs = [0u8; PATH_MAX];
            let n = shell.abs_path(raw, &mut abs);
            if n == 0 {
                puts(out, "du: path too long\n");
                status = 1;
                i += 1;
                continue;
            }
            let (b, u) = du_walk(&abs[..n], raw, opts, 0, true, out, &mut status);
            grand += b;
            grand_blocks += u;
            i += 1;
        }
    }
    if operands == 0 {
        let (b, u) = du_walk(b".", b".", opts, 0, true, out, &mut status);
        grand += b;
        grand_blocks += u;
        operands = 1;
    }
    if opts.total && operands > 0 {
        du_print(out, grand, grand_blocks, b"total", opts);
    }
    status
}

/// Parse one `sleep` operand into milliseconds. Accepts a decimal number
/// with an optional s/m/h/d suffix (`.` and trailing fraction allowed, up to
/// six fractional digits, truncated beyond that).
fn sleep_parse_ms(tok: &[u8]) -> Option<u128> {
    if tok.is_empty() {
        return None;
    }
    let mut i = 0usize;
    if tok[0] == b'+' {
        i = 1;
    } else if tok[0] == b'-' {
        return None;
    }
    let mut whole = 0u128;
    let mut digits = 0usize;
    while i < tok.len() && tok[i].is_ascii_digit() {
        whole = whole.checked_mul(10)?.checked_add((tok[i] - b'0') as u128)?;
        i += 1;
        digits += 1;
    }
    let mut frac = 0u128;
    let mut frac_scale = 1u128;
    let mut frac_digits = 0usize;
    if i < tok.len() && tok[i] == b'.' {
        i += 1;
        while i < tok.len() && tok[i].is_ascii_digit() {
            if frac_digits < 6 {
                frac = frac.checked_mul(10)?.checked_add((tok[i] - b'0') as u128)?;
                frac_scale *= 10;
            }
            frac_digits += 1;
            digits += 1;
            i += 1;
        }
    }
    if digits == 0 {
        return None;
    }
    let mult: u128 = if i == tok.len() {
        1000
    } else if i + 1 == tok.len() {
        match tok[i] {
            b's' => 1000,
            b'm' => 60_000,
            b'h' => 3_600_000,
            b'd' => 86_400_000,
            _ => return None,
        }
    } else {
        return None;
    };
    let base = whole.checked_mul(mult)?;
    Some(base + (frac * mult) / frac_scale)
}

const SLEEP_HELP: &[u8] = br#"Usage: sleep NUMBER[SUFFIX]...
  or:  sleep OPTION
Pause for NUMBER seconds.  SUFFIX may be 's' for seconds (the default),
'm' for minutes, 'h' for hours or 'd' for days.  NUMBER need not be an
integer.  Given two or more arguments, pause for the amount of time
specified by the sum of their values.

      --help     display this help and exit
      --version  output version information and exit

GNU coreutils online help: <https://www.gnu.org/software/coreutils/>
Report any translation bugs to <https://translationproject.org/team/>
Full documentation <https://www.gnu.org/software/coreutils/sleep>
or available locally via: info '(coreutils) sleep invocation'
"#;

fn cmd_sleep(_shell: &mut Shell, cmd: &Cmd, _: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut total_ms: u128 = 0;
    let mut operands = 0usize;
    let mut end_opts = false;
    for i in 1..cmd.argc {
        let raw = cmd.argv[i];
        if !end_opts && raw == b"--" {
            end_opts = true;
            continue;
        }
        if !end_opts && raw.len() > 2 && raw[0] == b'-' && raw[1] == b'-' {
            let body = &raw[2..];
            let eq = body.iter().position(|&c| c == b'=');
            let key: &[u8] = match eq { Some(q) => &body[..q], None => body };
            let opts: [(&[u8], u8); 2] = [(b"help", 1), (b"version", 2)];
            let mut hit: Option<(&[u8], u8)> = None;
            let mut exact: Option<(&[u8], u8)> = None;
            let mut count = 0usize;
            for &(opt, id) in opts.iter() {
                if opt.starts_with(key) {
                    count += 1;
                    if hit.is_none() { hit = Some((opt, id)); }
                    if opt.len() == key.len() { exact = Some((opt, id)); }
                }
            }
            if count == 0 {
                puts(out, "sleep: unrecognized option '");
                out.write(raw);
                puts(out, "'\nTry 'sleep --help' for more information.\n");
                return 1;
            }
            if exact.is_none() && count > 1 {
                puts(out, "sleep: option '");
                out.write(raw);
                puts(out, "' is ambiguous; possibilities:");
                for &(opt, _) in opts.iter() {
                    if opt.starts_with(key) {
                        puts(out, " '--");
                        out.write(opt);
                        puts(out, "'");
                    }
                }
                puts(out, "\nTry 'sleep --help' for more information.\n");
                return 1;
            }
            let (canon, found) = exact.or(hit).unwrap();
            if eq.is_some() {
                puts(out, "sleep: option '--");
                out.write(canon);
                puts(out, "' doesn't allow an argument\nTry 'sleep --help' for more information.\n");
                return 1;
            }
            if found == 1 {
                out.write(SLEEP_HELP);
            } else {
                puts(out, "sleep (Novus OS nsh) 1.0\n");
            }
            return 0;
        }
        if !end_opts && raw.len() > 1 && raw[0] == b'-' {
            let c = raw[1];
            puts(out, "sleep: invalid option -- '");
            putc(out, c);
            puts(out, "'\nTry 'sleep --help' for more information.\n");
            return 1;
        }
        let Some(ms) = sleep_parse_ms(raw) else {
            puts(out, "sleep: invalid time interval '");
            out.write(raw);
            puts(out, "'\nTry 'sleep --help' for more information.\n");
            return 1;
        };
        operands += 1;
        match total_ms.checked_add(ms) {
            Some(v) => total_ms = v,
            None => {
                puts(out, "sleep: invalid time interval '");
                out.write(raw);
                puts(out, "'\nTry 'sleep --help' for more information.\n");
                return 1;
            }
        }
    }
    if operands == 0 {
        puts(out, "sleep: missing operand\nTry 'sleep --help' for more information.\n");
        return 1;
    }
    /* The kernel parks at most 6000 ticks (60 s) per SYS_SLEEP call, so long
     * intervals are split into chunks. 100 Hz -> one tick per 10 ms; round
     * sub-tick intervals up so `sleep 0.001` actually yields the CPU. */
    let ticks = if total_ms == 0 { 0u64 } else {
        let t = (total_ms + 9) / 10;
        if t > u64::MAX as u128 { u64::MAX } else { t as u64 }
    };
    let mut remaining = ticks;
    while remaining > 0 {
        let chunk = remaining.min(6000);
        sys::sleep_ticks(chunk);
        remaining -= chunk;
    }
    0
}

/* ---- expr -------------------------------------------------------------- */

const EVAL_CAP: usize = 512;

#[derive(Clone, Copy)]
struct EVal {
    b: [u8; EVAL_CAP],
    len: usize,
}

impl EVal {
    const fn empty() -> EVal {
        EVal { b: [0; EVAL_CAP], len: 0 }
    }
    fn from_bytes(s: &[u8]) -> EVal {
        let mut v = EVal::empty();
        let n = s.len().min(EVAL_CAP);
        v.b[..n].copy_from_slice(&s[..n]);
        v.len = n;
        v
    }
    fn from_i128(x: i128) -> EVal {
        let mut tmp = [0u8; 48];
        let mut n = 0usize;
        let neg = x < 0;
        let mut u = x.unsigned_abs();
        if u == 0 {
            tmp[0] = b'0';
            n = 1;
        } else {
            while u > 0 {
                tmp[n] = b'0' + (u % 10) as u8;
                n += 1;
                u /= 10;
            }
            if neg {
                tmp[n] = b'-';
                n += 1;
            }
        }
        let mut v = EVal::empty();
        for i in 0..n {
            v.b[i] = tmp[n - 1 - i];
        }
        v.len = n;
        v
    }
    fn bytes(&self) -> &[u8] { &self.b[..self.len] }
}

/// Integer parse matching what expr arithmetic accepts: optional sign and
/// decimal digits, no whitespace, no trailing junk. Leading zeros are
/// accepted and do not by themselves change the stored string form.
fn eval_int(b: &[u8]) -> Option<i128> {
    if b.is_empty() { return None; }
    let mut i = 0usize;
    let mut neg = false;
    if b[0] == b'-' { neg = true; i = 1; }
    if i >= b.len() { return None; }
    let mut acc = 0u128;
    while i < b.len() {
        if !b[i].is_ascii_digit() { return None; }
        acc = acc.checked_mul(10)?.checked_add((b[i] - b'0') as u128)?;
        i += 1;
    }
    if neg {
        if acc == (i128::MAX as u128) + 1 { Some(i128::MIN) }
        else if acc <= i128::MAX as u128 { Some(-(acc as i128)) }
        else { None }
    } else if acc <= i128::MAX as u128 {
        Some(acc as i128)
    } else {
        None
    }
}

/// GNU expr parses substr POS/LENGTH with strtoumax-ish semantics: invalid
/// digits behave like 0 (yielding the empty string) while huge valid values
/// saturate instead of raising a non-integer error.
fn expr_substr_num(b: &[u8]) -> Option<i128> {
    if b.is_empty() { return Some(0); }
    let mut i = 0usize;
    let mut neg = false;
    if b[0] == b'-' { neg = true; i = 1; }
    else if b[0] == b'+' { i = 1; }
    if i >= b.len() { return Some(0); }
    let mut acc = 0u128;
    while i < b.len() {
        let c = b[i];
        if !c.is_ascii_digit() { return Some(0); }
        acc = acc.saturating_mul(10).saturating_add((c - b'0') as u128);
        i += 1;
    }
    if neg {
        if acc >= (i128::MAX as u128) + 1 { Some(i128::MIN) }
        else { Some(-(acc as i128)) }
    } else if acc > i128::MAX as u128 {
        Some(i128::MAX)
    } else {
        Some(acc as i128)
    }
}
fn eval_truthy(v: &EVal) -> bool {
    if v.len == 0 { return false; }
    match eval_int(v.bytes()) {
        Some(n) => n != 0,
        None => true,
    }
}

struct ExprParser<'a, 'b> {
    args: &'a [&'a [u8]],
    pos: usize,
    out: &'b mut dyn Sink,
}

impl<'a, 'b> ExprParser<'a, 'b> {
    fn msg(&mut self, m: &[u8]) {
        puts(self.out, "expr: ");
        self.out.write(m);
        putc(self.out, b'\n');
    }
    fn msg_arg(&mut self, pre: &[u8], arg: &[u8], post: &[u8]) {
        puts(self.out, "expr: ");
        self.out.write(pre);
        self.out.write(arg);
        self.out.write(post);
        putc(self.out, b'\n');
    }
    fn missing_after(&mut self, op: &[u8]) {
        self.msg_arg(b"syntax error: missing argument after '", op, b"'");
    }
    fn nonint(&mut self) {
        self.msg(b"non-integer argument");
    }
    fn expect_operand(&mut self, op: &[u8]) -> Result<EVal, ()> {
        if self.pos >= self.args.len() {
            self.missing_after(op);
            return Err(());
        }
        self.parse_primary()
    }
    fn parse_or(&mut self) -> Result<EVal, ()> {
        let mut left = self.parse_and()?;
        while self.pos < self.args.len() && self.args[self.pos] == b"|" {
            self.pos += 1;
            if self.pos >= self.args.len() { self.missing_after(b"|"); return Err(()); }
            let right = self.parse_and()?;
            if !eval_truthy(&left) {
                left = right;
            }
        }
        Ok(left)
    }
    fn parse_and(&mut self) -> Result<EVal, ()> {
        let mut left = self.parse_cmp()?;
        while self.pos < self.args.len() && self.args[self.pos] == b"&" {
            self.pos += 1;
            if self.pos >= self.args.len() { self.missing_after(b"&"); return Err(()); }
            let right = self.parse_cmp()?;
            if !(eval_truthy(&left) && eval_truthy(&right)) {
                left = EVal::from_i128(0);
            }
        }
        Ok(left)
    }
    fn parse_cmp(&mut self) -> Result<EVal, ()> {
        let mut left = self.parse_add()?;
        while self.pos < self.args.len() {
            let op = self.args[self.pos];
            let is_cmp = matches!(op, b"<" | b"<=" | b"=" | b"==" | b"!=" | b">" | b">=");
            if !is_cmp { break; }
            self.pos += 1;
            if self.pos >= self.args.len() { self.missing_after(op); return Err(()); }
            let right = self.parse_add()?;
            let r = match (eval_int(left.bytes()), eval_int(right.bytes())) {
                (Some(x), Some(y)) => match op {
                    b"<" => x < y, b"<=" => x <= y, b"=" | b"==" => x == y,
                    b"!=" => x != y, b">" => x > y, _ => x >= y,
                },
                _ => match op {
                    b"<" => left.bytes() < right.bytes(),
                    b"<=" => left.bytes() <= right.bytes(),
                    b"=" | b"==" => left.bytes() == right.bytes(),
                    b"!=" => left.bytes() != right.bytes(),
                    b">" => left.bytes() > right.bytes(),
                    _ => left.bytes() >= right.bytes(),
                },
            };
            left = EVal::from_i128(r as i128);
        }
        Ok(left)
    }
    fn parse_add(&mut self) -> Result<EVal, ()> {
        let mut left = self.parse_mul()?;
        while self.pos < self.args.len()
            && (self.args[self.pos] == b"+" || self.args[self.pos] == b"-")
        {
            let op = self.args[self.pos];
            self.pos += 1;
            if self.pos >= self.args.len() { self.missing_after(op); return Err(()); }
            let right = self.parse_mul()?;
            let (Some(x), Some(y)) = (eval_int(left.bytes()), eval_int(right.bytes())) else {
                self.nonint();
                return Err(());
            };
            let z = if op == b"+" { x.checked_add(y) } else { x.checked_sub(y) };
            let Some(z) = z else { self.msg(b"integer overflow"); return Err(()); };
            left = EVal::from_i128(z);
        }
        Ok(left)
    }
    fn parse_mul(&mut self) -> Result<EVal, ()> {
        let mut left = self.parse_colon()?;
        while self.pos < self.args.len()
            && (self.args[self.pos] == b"*" || self.args[self.pos] == b"/" || self.args[self.pos] == b"%")
        {
            let op = self.args[self.pos];
            self.pos += 1;
            if self.pos >= self.args.len() { self.missing_after(op); return Err(()); }
            let right = self.parse_colon()?;
            let (Some(x), Some(y)) = (eval_int(left.bytes()), eval_int(right.bytes())) else {
                self.nonint();
                return Err(());
            };
            let z = match op {
                b"*" => x.checked_mul(y),
                b"/" => {
                    if y == 0 { self.msg(b"division by zero"); return Err(()); }
                    x.checked_div(y)
                }
                _ => {
                    if y == 0 { self.msg(b"division by zero"); return Err(()); }
                    x.checked_rem(y)
                }
            };
            let Some(z) = z else { self.msg(b"integer overflow"); return Err(()); };
            left = EVal::from_i128(z);
        }
        Ok(left)
    }
    fn parse_colon(&mut self) -> Result<EVal, ()> {
        let mut left = self.parse_primary()?;
        while self.pos < self.args.len()
            && (self.args[self.pos] == b":" || self.args[self.pos] == b"match")
        {
            let op = self.args[self.pos];
            self.pos += 1;
            if self.pos >= self.args.len() { self.missing_after(op); return Err(()); }
            let right = self.parse_primary()?;
            left = self.expr_match(&left, &right)?;
        }
        Ok(left)
    }
    fn expr_match(&mut self, s: &EVal, pat: &EVal) -> Result<EVal, ()> {
        let mut prog = ReProg::blank(false);
        if compile_re(pat.bytes(), false, false, &mut prog).is_err() {
            self.msg(b"Invalid regular expression");
            return Err(());
        }
        let has_groups = re_has_groups(&prog);
        match re_capture_at(&prog, s.bytes()) {
            None => {
                /* GNU expr distinguishes a pattern with a group (empty
                 * string on failure) from a whole-match pattern (0). */
                if has_groups { Ok(EVal::empty()) } else { Ok(EVal::from_i128(0)) }
            }
            Some((a, b)) => {
                if has_groups {
                    Ok(EVal::from_bytes(&s.bytes()[a..b]))
                } else {
                    Ok(EVal::from_i128((b - a) as i128))
                }
            }
        }
    }
    fn parse_primary(&mut self) -> Result<EVal, ()> {
        if self.pos >= self.args.len() {
            self.msg(b"syntax error: missing operand");
            return Err(());
        }
        let tok = self.args[self.pos];
        if tok == b")" {
            self.msg_arg(b"syntax error: unexpected '", tok, b"'");
            return Err(());
        }
        if tok == b"(" {
            self.pos += 1;
            if self.pos >= self.args.len() { self.missing_after(b"("); return Err(()); }
            let v = self.parse_or()?;
            if self.pos >= self.args.len() || self.args[self.pos] != b")" {
                let last: &[u8] = if self.pos > 0 { self.args[self.pos - 1] } else { b"" };
                self.msg_arg(b"syntax error: expecting ')' after '", last, b"'");
                return Err(());
            }
            self.pos += 1;
            return Ok(v);
        }
        if tok == b"length" {
            self.pos += 1;
            if self.pos >= self.args.len() { self.missing_after(b"length"); return Err(()); }
            let s = self.parse_primary()?;
            return Ok(EVal::from_i128(s.len as i128));
        }
        if tok == b"index" {
            self.pos += 1;
            if self.pos >= self.args.len() { self.missing_after(b"index"); return Err(()); }
            let s = self.parse_primary()?;
            if self.pos >= self.args.len() { let last = self.args[self.pos - 1]; self.missing_after(last); return Err(()); }
            let chars = self.parse_primary()?;
            let mut found = 0i128;
            for (i, &c) in s.bytes().iter().enumerate() {
                if chars.bytes().contains(&c) {
                    found = i as i128 + 1;
                    break;
                }
            }
            return Ok(EVal::from_i128(found));
        }
        if tok == b"substr" {
            self.pos += 1;
            if self.pos >= self.args.len() { self.missing_after(b"substr"); return Err(()); }
            let s = self.parse_primary()?;
            if self.pos >= self.args.len() { let last = self.args[self.pos - 1]; self.missing_after(last); return Err(()); }
            let pv = self.parse_primary()?;
            if self.pos >= self.args.len() { let last = self.args[self.pos - 1]; self.missing_after(last); return Err(()); }
            let lv = self.parse_primary()?;
            let (Some(p), Some(l)) = (expr_substr_num(pv.bytes()), expr_substr_num(lv.bytes())) else {
                return Ok(EVal::empty());
            };
            if p < 1 || l < 1 { return Ok(EVal::empty()); }
            if p - 1 >= s.len as i128 { return Ok(EVal::empty()); }
            let start = (p - 1) as usize;
            let take = if l >= (s.len - start) as i128 { s.len - start } else { l as usize };
            return Ok(EVal::from_bytes(&s.bytes()[start..start + take]));
        }
        if tok == b"match" {
            self.pos += 1;
            if self.pos >= self.args.len() { self.missing_after(b"match"); return Err(()); }
            let s = self.parse_primary()?;
            if self.pos >= self.args.len() { let last = self.args[self.pos - 1]; self.missing_after(last); return Err(()); }
            let pat = self.parse_primary()?;
            return self.expr_match(&s, &pat);
        }
        if tok == b"+" {
            self.pos += 1;
            if self.pos >= self.args.len() { self.missing_after(b"+"); return Err(()); }
            let t = self.args[self.pos];
            self.pos += 1;
            return Ok(EVal::from_bytes(t));
        }
        self.pos += 1;
        Ok(EVal::from_bytes(tok))
    }
}

const EXPR_HELP: &str = r##"Usage: expr EXPRESSION
  or:  expr OPTION

      --help     display this help and exit
      --version  output version information and exit

Print the value of EXPRESSION to standard output.  A blank line below
separates increasing precedence groups.  EXPRESSION may be:

  ARG1 | ARG2       ARG1 if it is neither null nor 0, otherwise ARG2

  ARG1 & ARG2       ARG1 if neither argument is null or 0, otherwise 0

  ARG1 < ARG2       ARG1 is less than ARG2
  ARG1 <= ARG2      ARG1 is less than or equal to ARG2
  ARG1 = ARG2       ARG1 is equal to ARG2
  ARG1 != ARG2      ARG1 is unequal to ARG2
  ARG1 >= ARG2      ARG1 is greater than or equal to ARG2
  ARG1 > ARG2       ARG1 is greater than ARG2

  ARG1 + ARG2       arithmetic sum of ARG1 and ARG2
  ARG1 - ARG2       arithmetic difference of ARG1 and ARG2

  ARG1 * ARG2       arithmetic product of ARG1 and ARG2
  ARG1 / ARG2       arithmetic quotient of ARG1 divided by ARG2
  ARG1 % ARG2       arithmetic remainder of ARG1 divided by ARG2

  STRING : REGEXP   anchored pattern match of REGEXP in STRING

  match STRING REGEXP        same as STRING : REGEXP
  substr STRING POS LENGTH   substring of STRING, POS counted from 1
  index STRING CHARS         index in STRING where any CHARS is found, or 0
  length STRING              length of STRING
  + TOKEN                    interpret TOKEN as a string, even if it is a
                               keyword like 'match' or an operator like '/'

  ( EXPRESSION )             value of EXPRESSION

Beware that many operators need to be escaped or quoted for shells.
Comparisons are arithmetic if both ARGs are numbers, else lexicographical.
Pattern matches return the string matched between \( and \) or null; if
\( and \) are not used, they return the number of characters matched or 0.

Exit status is 0 if EXPRESSION is neither null nor 0, 1 if EXPRESSION is null
or 0, 2 if EXPRESSION is syntactically invalid, and 3 if an error occurred.

GNU coreutils online help: <https://www.gnu.org/software/coreutils/>
Report any translation bugs to <https://translationproject.org/team/>
Full documentation <https://www.gnu.org/software/coreutils/expr>
or available locally via: info '(coreutils) expr invocation'
"##;

fn cmd_expr(_shell: &mut Shell, cmd: &Cmd, _: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut start = 1usize;
    if cmd.argc > 1 && cmd.argv[1] == b"--" {
        start = 2;
    } else if cmd.argc == 2 {
        /* GNU expr accepts --help/--version (and unique prefixes) only when
         * they are the sole option argument; otherwise --help is an operand. */
        let a = cmd.argv[1];
        if a.starts_with(b"--") && a.len() > 2 {
            let rest = &a[2..];
            if rest.iter().all(|c| c.is_ascii_alphanumeric()) && b"help".starts_with(rest) {
                puts(out, EXPR_HELP);
                return 0;
            }
            if rest.iter().all(|c| c.is_ascii_alphanumeric()) && b"version".starts_with(rest) {
                puts(out, "expr (Novus OS nsh) 1.0\n");
                return 0;
            }
        }
    }
    if start >= cmd.argc {
        puts(out, "expr: missing operand\nTry 'expr --help' for more information.\n");
        return 2;
    }
    let args = &cmd.argv[start..cmd.argc];
    let mut p = ExprParser { args, pos: 0, out };
    match p.parse_or() {
        Ok(v) => {
            if p.pos < args.len() {
                let a = args[p.pos];
                p.msg_arg(b"syntax error: unexpected argument '", a, b"'");
                return 2;
            }
            out.write(v.bytes());
            putc(out, b'\n');
            if eval_truthy(&v) { 0 } else { 1 }
        }
        Err(()) => 2,
    }
}

fn find_sub(hay: &[u8], needle: &[u8]) -> Option<usize> {
    if needle.len() > hay.len() {
        return None;
    }
    for i in 0..=(hay.len() - needle.len()) {
        if &hay[i..i + needle.len()] == needle {
            return Some(i);
        }
    }
    None
}

/// Read the value of a fixed key on one flat mounts.json line.
fn json_field<'a>(line: &'a [u8], key: &[u8]) -> Option<&'a [u8]> {
    let mut pat = [0u8; 24];
    let mut n = 0;
    pat[n] = b'"'; n += 1;
    for &b in key.iter() {
        if n + 4 >= pat.len() { return None; }
        pat[n] = b; n += 1;
    }
    pat[n] = b'"'; n += 1;
    pat[n] = b':'; n += 1;
    pat[n] = b'"'; n += 1;
    let at = find_sub(line, &pat[..n])? + n;
    let mut end = at;
    while end < line.len() && line[end] != b'"' {
        end += 1;
    }
    if end == at { None } else { Some(&line[at..end]) }
}

fn list_mounts(out: &mut dyn Sink) -> i32 {
    let mut table = [fs::MountInfo::zeroed(); fs::MOUNT_MAX];
    let n = fs::mounts(&mut table);
    if n < 0 {
        puts(out, "mounts: kernel rejected the request\n");
        return 1;
    }
    puts(out, "MOUNT POINT          DEVICE       FSTYPE      MODE\n");
    if n == 0 {
        puts(out, "(no mounts)\n");
    }
    for i in 0..n as usize {
        let m = &table[i];
        if m.active == 0 {
            continue;
        }
        put_pad(out, m.path(), 21);
        put_pad(out, m.dev(), 13);
        put_pad(out, m.fstype(), 12);
        puts(out, if m.readonly != 0 { "ro\n" } else { "rw\n" });
    }
    0
}

fn cmd_drives(_shell: &mut Shell, _cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    list_mounts(out)
}

/// Is `path` already a live mount point? `mount -a` replays the configured
/// table, but boot has already mounted everything in it and the kernel refuses
/// a second mount on a path that is in use (vfs_mount_add returns -1). A blind
/// replay therefore reported every configured volume as "not mounted" on a
/// system that was in fact fully mounted.
fn is_mounted(path: &[u8]) -> bool {
    let mut table = [fs::MountInfo::zeroed(); fs::MOUNT_MAX];
    let n = fs::mounts(&mut table);
    if n <= 0 {
        return false;
    }
    for i in 0..n as usize {
        let m = &table[i];
        if m.active != 0 && m.path().as_bytes() == path {
            return true;
        }
    }
    false
}

/// mount [-a] | mount <dev> <path> [fstype]
fn cmd_mount(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    if cmd.argc == 1 {
        return list_mounts(out);
    }
    if cmd.argv[1] == b"-a" {
        let fd = match fs::open("/.novusfs/mounts.json", false) {
            Some(value) => value,
            None => { puts(out, "mount: cannot open /.novusfs/mounts.json\n"); return 1; }
        };
        let mut text = [0u8; 4096];
        let n = fs::read(fd, &mut text);
        fs::close(fd);
        if n <= 0 {
            puts(out, "mount: cannot read the mount table\n");
            return 1;
        }
        let mut failed = 0i32;
        let mut start = 0usize;
        let len = n as usize;
        while start < len {
            let mut end = start;
            while end < len && text[end] != b'\n' { end += 1; }
            let line = &text[start..end];
            start = if end < len { end + 1 } else { end };
            let path = json_field(line, b"path");
            let dev = json_field(line, b"dev");
            let fstype = json_field(line, b"fstype");
            if let (Some(p), Some(d), Some(f)) = (path, dev, fstype) {
                if p.len() != 1 || p[0] != b'/' {
                    /* Already mounted where the table wants it: that is the
                     * state this command is trying to reach, so skip it. */
                    if is_mounted(p) {
                        continue;
                    }
                    if !fs::mount(to_str(p), to_str(d), to_str(f)) {
                        failed += 1;
                        puts(out, "mount: ");
                        puts(out, to_str(p));
                        puts(out, " (");
                        puts(out, to_str(d));
                        puts(out, ") not mounted\n");
                    }
                }
            }
        }
        if failed > 0 {
            puts(out, "mount: ");
            put_dec(out, failed as u64);
            puts(out, " volume(s) not mounted\n");
        }
        return list_mounts(out);
    }
    if cmd.argc < 3 {
        puts(out, "usage: mount [-a] | mount <dev> <path> [fstype]\n");
        return 2;
    }
    let mut abs = [0u8; PATH_MAX];
    let n = shell.abs_path(cmd.argv[2], &mut abs);
    if n == 0 {
        puts(out, "mount: path too long\n");
        return 1;
    }
    let fstype = if cmd.argc > 3 { to_str(cmd.argv[3]) } else { "auto" };
    if fs::mount(to_str(&abs[..n]), to_str(cmd.argv[1]), fstype) {
        0
    } else {
        puts(out, "mount: failed (unknown device, volume or mount point)\n");
        1
    }
}

fn cmd_umount(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    if cmd.argc < 2 {
        puts(out, "usage: umount <path>\n");
        return 2;
    }
    let mut abs = [0u8; PATH_MAX];
    let n = shell.abs_path(cmd.argv[1], &mut abs);
    if n == 0 {
        puts(out, "umount: path too long\n");
        return 1;
    }
    let rc = fs::umount_result(to_str(&abs[..n]));
    if rc == 0 { return 0; }
    puts(out, if rc == crate::sys::SVC_EBUSY { "umount: volume is busy\n" }
              else if rc == crate::sys::SVC_EIO { "umount: could not sync volume\n" }
              else { "umount: not mounted or invalid path\n" });
    1
}

/* ---- novusd: file-backed command channel -------------------------------- */

fn novusd_read(path: &str, buf: &mut [u8]) -> Option<usize> {
    let fd = fs::open(path, false)?;
    let n = fs::read(fd, buf);
    fs::close(fd);
    if n < 0 { None } else { Some(n as usize) }
}

fn cmd_novusd(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    use crate::novusd_proto as np;

    let req_path = core::str::from_utf8(np::REQ_PATH).unwrap_or("");
    let rsp_path = core::str::from_utf8(np::RSP_PATH).unwrap_or("");

    // The daemon has no cwd of its own, so resolve path-like arguments here.
    let wants_path = matches!(cmd.argv.get(0).copied().unwrap_or(&[]),
        b"scan" | b"update" | b"schedule" | b"online");
    let mut abs = [0u8; PATH_MAX];
    let mut args = [0u8; 240];
    let mut n = 0usize;
    for i in 1..cmd.argc {
        let mut a = cmd.argv[i];
        if a.is_empty() || n >= args.len() {
            continue;
        }
        if i == 1 && wants_path {
            let len = shell.abs_path(a, &mut abs);
            if len > 0 {
                a = &abs[..len];
            }
        }
        if n > 0 {
            args[n] = b' ';
            n += 1;
        }
        let take = a.len().min(args.len() - n);
        args[n..n + take].copy_from_slice(&a[..take]);
        n += take;
    }

    let mut rbuf = [0u8; 4096];
    let seq = novusd_read(rsp_path, &mut rbuf)
        .and_then(|len| np::response_from(&rbuf[..len]).ok())
        .map(|rsp| rsp.seq.wrapping_add(1))
        .unwrap_or(1);

    let req = np::make_request(seq, 0, &args[..n]);
    let _ = fs::mkdir("/temp");
    let _ = fs::mkdir("/temp/novusd");
    let Ok(fd) = fs::openat(fs::AT_FDCWD, req_path, fs::O_WRONLY | fs::O_CREAT) else {
        puts(out, "novusd: cannot open request file\n");
        return 1;
    };
    let _ = fs::write(fd, crate::ipc::bytes_of(&req));
    fs::close(fd);

    // Console-mode nsh constructs Shell with no cached port; look sysinfo up
    // here so the daemon can still be started from a serial session.
    let sys_port = if shell.sys_port != 0 {
        shell.sys_port
    } else {
        crate::ipc::lookup(sinfo::PORT_NAME).unwrap_or(0)
    };

    // APPS_ERUNNING (-100) means the resident daemon is already serving.
    if sys_port != 0 {
        match sinfo::spawn_name(sys_port, "novusd") {
            Some(rc) if rc >= 0 || rc == -100 => {}
            Some(rc) => {
                puts(out, "novusd: spawn refused (");
                put_dec(out, rc.unsigned_abs() as u64);
                puts(out, ")\n");
                return 1;
            }
            None => {
                puts(out, "novusd: sysinfo unavailable\n");
                return 1;
            }
        }
    }

    let start = if sys_port != 0 {
        sinfo::stats(sys_port).map(|s| s.uptime).unwrap_or(0)
    } else {
        0
    };
    let mut spins = 0u32;
    loop {
        if let Some(len) = novusd_read(rsp_path, &mut rbuf) {
            if let Ok(rsp) = np::response_from(&rbuf[..len]) {
                if rsp.magic == *np::RSP_MAGIC && rsp.seq == seq {
                    let take = (rsp.len as usize).min(rsp.out.len());
                    putb(out, &rsp.out[..take]);
                    return if rsp.code == 0 { 0 } else { 1 };
                }
            }
        }
        spins = spins.wrapping_add(1);
        if spins & 0x3F == 0 && sys_port != 0 {
            let now = sinfo::stats(sys_port).map(|s| s.uptime).unwrap_or(start);
            if now.wrapping_sub(start) > 1200 {
                puts(out, "novusd: daemon did not answer\n");
                return 1;
            }
        }
        /* B-39: park a tick between polls. While this spun, the 1200-tick
         * deadline below could never be reached (uptime barely moved per
         * poll), so a hung novusd meant an infinite busy loop instead of a
         * "did not answer" after 12 s. */
        crate::sys::sleep_ticks(1);
    }
}

/* ---- dispatch ---------------------------------------------------------- */

/// Longest line an alias expansion can produce: an interactive line
/// (nsh::LINE_MAX, 320) with the alias name swapped for its value (at most 48
/// bytes longer), plus room for the arguments re-quoted.
const ALIAS_LINE_MAX: usize = 512;

fn alias_put(line: &mut [u8], n: &mut usize, b: u8) -> bool {
    if *n >= line.len() {
        return false;
    }
    line[*n] = b;
    *n += 1;
    true
}

/// Append one argument, quoted so the second parse sees exactly the bytes the
/// first parse produced. Arguments have already been unquoted and glob-expanded
/// once; pasting them back bare would expand `$`/`*` a second time.
fn alias_put_arg(line: &mut [u8], n: &mut usize, arg: &[u8]) -> bool {
    if !arg.iter().any(|&b| b == b'\'') {
        if !alias_put(line, n, b'\'') {
            return false;
        }
        for &b in arg {
            if !alias_put(line, n, b) {
                return false;
            }
        }
        return alias_put(line, n, b'\'');
    }
    /* A single quote cannot live inside single quotes; use double quotes and
     * escape the three bytes the parser still treats specially there. */
    if !alias_put(line, n, b'"') {
        return false;
    }
    for &b in arg {
        if b == b'"' || b == b'\\' || b == b'$' {
            if !alias_put(line, n, b'\\') {
                return false;
            }
        }
        if !alias_put(line, n, b) {
            return false;
        }
    }
    alias_put(line, n, b'"')
}

/// Run `alias_val` with the caller's arguments appended. Reports an expansion
/// that cannot fit instead of dropping the tail of the command line.
fn run_alias_value(
    shell: &mut Shell,
    alias_val: &[u8],
    cmd: &Cmd,
    stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    let mut line = [0u8; ALIAS_LINE_MAX];
    let mut n = 0usize;
    let mut fits = true;
    for &b in alias_val {
        if !alias_put(&mut line, &mut n, b) {
            fits = false;
            break;
        }
    }
    for k in 1..cmd.argc {
        if !fits {
            break;
        }
        fits = alias_put(&mut line, &mut n, b' ') && alias_put_arg(&mut line, &mut n, cmd.argv[k]);
    }
    if !fits {
        puts(out, "alias: ");
        putb(out, cmd.argv[0]);
        puts(out, ": expansion too long\n");
        return 1;
    }
    shell.run_line_inherit(&line[..n], out, stdin)
}

/// Split a `NAME=value` word into the variable name and its value. `None`
/// when there is no `=`, the name is empty, longer than the 16-byte variable
/// slot, or holds a byte a POSIX name cannot (`LC_ALL` and `_x1` pass,
/// `1A=x` and `a-b=x` do not).
pub(crate) fn split_assignment(word: &[u8]) -> Option<(&[u8], &[u8])> {
    let mut eq = None;
    for (i, &b) in word.iter().enumerate() {
        if b == b'=' {
            eq = Some(i);
            break;
        }
    }
    let p = eq?;
    if p == 0 || p > 16 {
        return None;
    }
    let first = word[0];
    if !(first == b'_' || first.is_ascii_alphabetic()) {
        return None;
    }
    for &b in &word[1..p] {
        if !(b == b'_' || b.is_ascii_alphanumeric()) {
            return None;
        }
    }
    Some((&word[..p], &word[p + 1..]))
}

/// Resolve and run a command. Returns the exit status (127 = not found).
pub fn run(shell: &mut Shell, cmd: &Cmd, stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    if cmd.argc == 0 {
        return 0;
    }
    /* Leading `NAME=value` words. A bare one (`HOME=/x`) stores the variable
     * in the shell, as every POSIX shell does; in front of a command
     * (`LC_ALL=C grep x f`, `TMPDIR=/temp cp a b`) it applies to that one
     * command and the previous value - or the fact that there was none -
     * comes back afterwards. Before this the whole `NAME=value` went to the
     * command lookup as a name: `HOME=/x` printed "HOME=/x: command not
     * found" and left HOME untouched, and every `FOO=bar cmd` line in a
     * script failed with status 127 without running cmd at all. */
    let mut assign_end = 0usize;
    while assign_end < cmd.argc && split_assignment(cmd.argv[assign_end]).is_some() {
        assign_end += 1;
    }
    if assign_end > 0 {
        for k in 0..assign_end {
            if let Some((n, _)) = split_assignment(cmd.argv[k]) {
                if shell.is_var_readonly(n) {
                    puts(out, "nsh: ");
                    putb(out, n);
                    puts(out, ": readonly variable\n");
                    return 1;
                }
            }
        }
        if assign_end == cmd.argc {
            for k in 0..assign_end {
                if let Some((n, v)) = split_assignment(cmd.argv[k]) {
                    shell.set_var(n, v);
                }
            }
            /* A bare assignment reports the status of its last `$(...)`,
             * like bash: `x=$(false)` is status 1. */
            return cmd.subst_status;
        }
        #[derive(Clone, Copy)]
        struct Save {
            name: [u8; 16],
            val: [u8; 64],
            nlen: usize,
            vlen: usize,
            existed: bool,
            exported: bool,
        }
        let blank = Save { name: [0u8; 16], val: [0u8; 64], nlen: 0, vlen: 0, existed: false, exported: false };
        let mut saves = [blank; MAX_ARGS];
        let count = assign_end;
        for k in 0..count {
            let (n, v) = match split_assignment(cmd.argv[k]) {
                Some(pair) => pair,
                None => break,
            };
            saves[k].nlen = n.len();
            saves[k].name[..n.len()].copy_from_slice(n);
            saves[k].exported = shell.is_var_exported(n);
            if let Some(old) = shell.get_var(n) {
                let m = old.len().min(64);
                saves[k].val[..m].copy_from_slice(&old[..m]);
                saves[k].vlen = m;
                saves[k].existed = true;
            }
            shell.set_var(n, v);
            shell.set_var_exported(n, true);
        }
        let mut sub = Cmd::new();
        sub.argc = cmd.argc - count;
        for k in 0..sub.argc {
            sub.argv[k] = cmd.argv[k + count];
        }
        sub.redir_in = cmd.redir_in;
        sub.redir_out = cmd.redir_out;
        sub.append = cmd.append;
        sub.too_long = cmd.too_long;
        sub.bad_fd = cmd.bad_fd;
        sub.subst_status = cmd.subst_status;
        let rc = run(shell, &sub, stdin, out);
        /* Restore newest first so `A=1 A=2 cmd` puts back what was true
         * before the first assignment, not the intermediate `A=1`. */
        let mut k = count;
        while k > 0 {
            k -= 1;
            let name = &saves[k].name[..saves[k].nlen];
            if saves[k].existed {
                let val = &saves[k].val[..saves[k].vlen];
                shell.set_var(name, val);
                shell.set_var_exported(name, saves[k].exported);
            } else {
                shell.del_var(name);
            }
        }
        return rc;
    }
    let name = cmd.argv[0];

    // User-defined aliases. The value replaces the name and the caller's
    // arguments are appended, so `alias l='ls -l'` followed by `l /tmp` still
    // lists /tmp. The old code ran the bare value and dropped every argument -
    // and because the value usually starts with the aliased word itself
    // (`alias ls='ls -l'`), it also re-expanded without end.
    let mut aval = [0u8; 64];
    let mut avlen = 0usize;
    if let Some(v) = shell.get_alias(name) {
        avlen = v.len();
        aval[..avlen].copy_from_slice(v);
    }
    if avlen > 0 && !shell.alias_in_flight(name) {
        if !shell.alias_enter(name) {
            puts(out, "alias: ");
            putb(out, name);
            puts(out, ": expansion nested too deep\n");
            return 1;
        }
        let rc = run_alias_value(shell, &aval[..avlen], cmd, stdin, out);
        shell.alias_leave();
        return rc;
    }

    run_direct(shell, cmd, stdin, out)
}

/// Run a command that is already resolved past the alias table: a builtin,
/// the opt-in cmd.exe compatibility alias, or a bundled application.
/// [`run`] calls this after the alias lookup, and `command` calls it directly
/// so `command ls` bypasses `alias ls='ls -l'`.
fn run_direct(shell: &mut Shell, cmd: &Cmd, stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    if cmd.argc == 0 {
        return 0;
    }
    let name = cmd.argv[0];
    if let Some(f) = lookup_builtin(name) {
        return f(shell, cmd, stdin, out);
    }

    // Optional cmd.exe compatibility aliases (default off).
    if shell.cmd_aliases {
        let real: &str = match to_str(name) {
            "dir" => "ls",
            "copy" => "cp",
            "del" => "rm",
            "move" => "mv",
            "type" => "cat",
            "cls" => "clear",
            _ => "",
        };
        if !real.is_empty() {
            if let Some(f) = lookup_builtin(real.as_bytes()) {
                return f(shell, cmd, stdin, out);
            }
        }
    }

    // Native NUC executable by path: `./hello.nuc`, `/tmp/a.out`,
    // `hello.nuc`. A bare name with no slash is only considered when it has
    // the `.nuc` suffix so ordinary registered app names still dispatch below.
    let has_slash = name.contains(&b'/');
    let ends_nuc = name.ends_with(b".nuc");
    if has_slash || ends_nuc {
        let mut abs = [0u8; PATH_MAX];
        let n = shell.abs_path(name, &mut abs);
        let path = to_str(&abs[..n]);
        if fs::stat(path).is_some() {
            return run_nuc_file(shell, name, out);
        }
        if has_slash {
            puts(out, to_str(name));
            puts(out, ": no such file or directory\n");
            return 127;
        }
    }

    // External: a registered built-in application launched by name.
    if shell.sys_port != 0 {
        if let Some(rc) = sinfo::spawn_name(shell.sys_port, to_str(name)) {
            if rc >= 0 {
                return 0;
            }
        }
    }
    puts(out, to_str(name));
    puts(out, ": command not found\n");
    127
}

/* Report the 3D engine and optionally rasterise a small triangle into a
 * vidmem object. The object is never presented, so this cannot disturb the
 * desktop; it exercises the whole syscall path end to end. */
fn cmd_gfx3d(_shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut q = sys::Gfx3dQuery {
        available: 0, intel_ready: 0, intel_gen: 0, max_vertices: 0,
        max_pixels: 0, backend: 0, triangles: 0, reserved: 0,
    };
    if sys::gfx3d_query(&mut q) < 0 {
        puts(out, "gfx3d: syscall unavailable (kernel built without DWM)\n");
        return 1;
    }
    puts(out, "gfx3d: engine=");
    put_dec(out, q.available as u64);
    puts(out, " intel=");
    put_dec(out, q.intel_ready as u64);
    puts(out, " gen=");
    put_dec(out, q.intel_gen as u64);
    puts(out, " last_triangles=");
    put_dec(out, q.triangles as u64);
    puts(out, "\n");
    if cmd.argc < 2 || to_str(cmd.argv[1]) != "demo" {
        puts(out, "usage: gfx3d demo\n");
        return 0;
    }
    let one = 1i32 << 16;
    let handle = sys::vmem_alloc(32 * 32 * 4, 0);
    if handle == 0 {
        puts(out, "gfx3d: vidmem allocation failed\n");
        return 1;
    }
    let v = [
        sys::Gfx3dVertex { x: -12 * one, y: -10 * one, z: 0, color: 0xFFFF0000 },
        sys::Gfx3dVertex { x:  12 * one, y: -10 * one, z: 0, color: 0xFFFF0000 },
        sys::Gfx3dVertex { x:  0,        y:  12 * one, z: 0, color: 0xFFFF0000 },
    ];
    let mut g = sys::Gfx3dCmd {
        target: handle, flags: sys::GFX3D_F_CLEAR | sys::GFX3D_F_DEPTH,
        x: 0, y: 0, w: 32, h: 32, vertices_va: v.as_ptr() as u32, count: 3,
        matrix: [0; 16], light: [0; 3], clear: 0xFF000000, pad: 0,
    };
    g.matrix[0] = one;
    g.matrix[5] = one;
    g.matrix[10] = one;
    g.matrix[15] = one;
    let rc = sys::gfx3d_draw(&g);
    puts(out, "gfx3d demo: triangles=");
    put_dec(out, if rc < 0 { 0 } else { rc as u64 });
    puts(out, "\n");
    sys::vmem_free(handle);
    if rc < 0 { 1 } else { 0 }
}

fn cmd_version(_shell: &mut Shell, _cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    puts(out, "Novus OS ");
    puts(out, env!("NOVUS_VERSION"));
    puts(out, " (");
    puts(out, env!("NOVUS_VERSION_NAME"));
    puts(out, ")\n");
    0
}

/* ---- test / [ ---------------------------------------------------------- */

/// The `set -o` option names nsh implements, shared by `set -o`/`set +o`
/// listing, `set -o NAME` and `test -o NAME` so the three can never drift
/// apart (they used to: `test -o` answered false for every name even after
/// `set -e`/`-u`/`-o pipefail`/`-x` existed).
const SHELL_OPT_NAMES: [&[u8]; 4] = [b"errexit", b"nounset", b"pipefail", b"xtrace"];

/// Current value of a `set -o` option, `None` for a name nsh does not know.
fn shell_opt_get(shell: &Shell, name: &[u8]) -> Option<bool> {
    match name {
        b"errexit" => Some(shell.opt_e),
        b"nounset" => Some(shell.opt_u),
        b"pipefail" => Some(shell.opt_pipefail),
        b"xtrace" => Some(shell.opt_x),
        _ => None,
    }
}

/// Set a `set -o` option; false when the name is unknown (nothing changes).
fn shell_opt_set(shell: &mut Shell, name: &[u8], on: bool) -> bool {
    match name {
        b"errexit" => shell.opt_e = on,
        b"nounset" => shell.opt_u = on,
        b"pipefail" => shell.opt_pipefail = on,
        b"xtrace" => shell.opt_x = on,
        _ => return false,
    }
    true
}

/// Unary operators `test` understands. nsh has no permission bits, symlinks
/// or timestamps of its own (`fs::Stat` carries only size + MODE_FILE/DIR),
/// so only the questions that map onto real state are accepted here; `-r`,
/// `-w`, `-x` are answered from session access, while `-L`/`-h` (symlink) and
/// `-b`/`-c`/`-p`/`-S` (device/fifo/socket) are accepted and always false
/// because NovusFS has none of those object types (instead of failing with
/// "unary operator expected" and turning a test into a syntax error).
/// `-o NAME` asks whether a `set -o` option is on (bash's `[ -o errexit ]`,
/// unknown names are just false); `-v NAME` tests whether a variable is set
/// (an empty value still counts) and accepts `$1`-style positional indexes
/// (`0` is always set, a `+` sign and leading zeroes are accepted).
fn test_is_unary(op: &[u8]) -> bool {
    matches!(op, b"-e" | b"-a" | b"-f" | b"-d" | b"-s" | b"-n" | b"-z" | b"-o" | b"-v"
        | b"-r" | b"-w" | b"-x" | b"-L" | b"-h" | b"-b" | b"-c" | b"-p" | b"-S" | b"-t")
}

/// Binary operators (`=`/`==`/`!=`/`<`/`>` are byte-wise string compares;
/// the `-eq` family is decimal `i64`; `-nt`/`-ot`/`-ef` need timestamps or
/// inode numbers nsh cannot see, so they are not accepted).
fn test_is_binary(op: &[u8]) -> bool {
    matches!(op,
        b"=" | b"==" | b"!=" | b"<" | b">"
        | b"-eq" | b"-ne" | b"-lt" | b"-le" | b"-gt" | b"-ge")
}

/// Decimal `i64` the way `test` reads integers: optional `+`/`-`, digits
/// only (leading zeros are decimal: `010 -eq 10`), no hex, no spaces, no
/// overflow. `None` makes the caller print `<arg>: integer expected`.
fn test_int(s: &[u8]) -> Option<i64> {
    if s.is_empty() {
        return None;
    }
    let mut i = 0usize;
    let mut neg = false;
    if s[0] == b'+' || s[0] == b'-' {
        neg = s[0] == b'-';
        i = 1;
    }
    if i >= s.len() {
        return None;
    }
    /* Accumulate in negative space so i64::MIN itself is reachable. */
    let mut v: i64 = 0;
    while i < s.len() {
        let b = s[i];
        if !b.is_ascii_digit() {
            return None;
        }
        let d = (b - b'0') as i64;
        v = v.checked_mul(10)?.checked_sub(d)?;
        i += 1;
    }
    if neg {
        Some(v)
    } else {
        v.checked_neg()
    }
}

/// `test -v NAME`: a valid variable name is set when nsh has it at all
/// (empty value included); an all-digit argument (optional `+`/`-`) names
/// positional parameter `$N`, where `$0` always exists and a negative or
/// out-of-range index is unset. Anything else (subscripts, punctuation) is
/// not a legal identifier in nsh and answers false.
fn test_var_is_set(shell: &Shell, arg: &[u8]) -> bool {
    if arg.is_empty() {
        return false;
    }
    let (sign, digits) = if arg[0] == b'+' || arg[0] == b'-' {
        (arg[0], &arg[1..])
    } else {
        (0, arg)
    };
    if !digits.is_empty() && digits.iter().all(|b| b.is_ascii_digit()) {
        let mut idx = 0usize;
        for &b in digits {
            idx = idx.saturating_mul(10).saturating_add((b - b'0') as usize);
        }
        if idx == 0 {
            return true;
        }
        return sign != b'-' && shell.positional(idx).is_some();
    }
    read_is_ident(arg) && shell.get_var(arg).is_some()
}

fn test_apply_unary(shell: &mut Shell, op: &[u8], arg: &[u8], tty: bool) -> bool {
    if matches!(op, b"-L" | b"-h" | b"-b" | b"-c" | b"-p" | b"-S") {
        return false;
    }
    match op {
        b"-t" => {
            if arg.is_empty() || !arg.iter().all(|b| b.is_ascii_digit()) {
                return false;
            }
            let mut fd = 0usize;
            for &b in arg {
                fd = fd.saturating_mul(10).saturating_add((b - b'0') as usize);
            }
            return fd == 1 && tty;
        }
        b"-n" => !arg.is_empty(),
        b"-z" => arg.is_empty(),
        b"-o" => shell_opt_get(shell, arg).unwrap_or(false),
        b"-v" => test_var_is_set(shell, arg),
        b"-e" | b"-a" | b"-f" | b"-d" | b"-s" | b"-r" | b"-w" | b"-x" => {
            /* An empty pathname never names a file; abs_path("") would
             * otherwise fold it to the current directory and make
             * `test -d ""` falsely succeed. */
            if arg.is_empty() {
                return false;
            }
            let mut abs = [0u8; PATH_MAX];
            let n = shell.abs_path(arg, &mut abs);
            match fs::stat(to_str(&abs[..n])) {
                Some(st) => match op {
                    b"-f" => st.mode == fs::MODE_FILE,
                    b"-d" => st.mode == fs::MODE_DIR,
                    /* Directories report st_size 0 through SYS_STAT but
                     * are non-empty entries in GNU/POSIX test; match that
                     * behaviour instead of claiming every directory is
                     * empty. */
                    b"-s" => st.size > 0 || st.mode == fs::MODE_DIR,
                    /* NovusFS has no per-file mode bits: readability and
                     * writability are governed by the session, so an entry
                     * the session can stat is readable and writable. There
                     * is no execute bit either; only directories support
                     * traversal, which is what -x tests. */
                    b"-r" | b"-w" => true,
                    b"-x" => st.mode == fs::MODE_DIR,
                    _ => true,
                },
                None => false,
            }
        }
        _ => false,
    }
}

/// Applied only after [`test_is_binary`] accepted `op`; `Err` names the
/// operand that was not an integer so the caller can report it.
fn test_apply_binary<'x>(a: &'x [u8], op: &[u8], b: &'x [u8]) -> Result<bool, &'x [u8]> {
    Ok(match op {
        b"=" | b"==" => a == b,
        b"!=" => a != b,
        b"<" => a < b,
        b">" => a > b,
        _ => {
            let x = match test_int(a) {
                Some(v) => v,
                None => return Err(a),
            };
            let y = match test_int(b) {
                Some(v) => v,
                None => return Err(b),
            };
            match op {
                b"-eq" => x == y,
                b"-ne" => x != y,
                b"-lt" => x < y,
                b"-le" => x <= y,
                b"-gt" => x > y,
                _ => x >= y,
            }
        }
    })
}

struct Tester<'a, 'b> {
    shell: &'a mut Shell,
    args: &'b [&'b [u8]],
    pos: usize,
    prog: &'b str,
    out: &'a mut dyn Sink,
    depth: u8,
}

impl<'a, 'b> Tester<'a, 'b> {
    fn fail_arg(&mut self, arg: &[u8], msg: &str) -> Option<bool> {
        puts(self.out, self.prog);
        puts(self.out, ": ");
        putb(self.out, arg);
        puts(self.out, ": ");
        puts(self.out, msg);
        putc(self.out, b'\n');
        None
    }

    fn fail_msg(&mut self, msg: &str) -> Option<bool> {
        puts(self.out, self.prog);
        puts(self.out, ": ");
        puts(self.out, msg);
        putc(self.out, b'\n');
        None
    }

    /// Two-argument rules: `! x` or `OP x`.
    fn eval2(&mut self, a0: &[u8], a1: &[u8]) -> Option<bool> {
        if a0 == b"!" {
            return Some(a1.is_empty());
        }
        if test_is_unary(a0) {
            let tty = self.out.is_tty();
            return Some(test_apply_unary(self.shell, a0, a1, tty));
        }
        self.fail_arg(a0, "unary operator expected")
    }

    /// Three-argument rules: `A OP B`, `! A B`, `( A )`.
    fn eval3(&mut self, a0: &[u8], a1: &[u8], a2: &[u8]) -> Option<bool> {
        if test_is_binary(a1) {
            return match test_apply_binary(a0, a1, a2) {
                Ok(v) => Some(v),
                Err(bad) => self.fail_arg(bad, "integer expected"),
            };
        }
        /* `test x -a y` is the 3-argument form: both operands are the
         * one-word truth tests and `-a`/`-o` combine them. */
        if a1 == b"-a" {
            return Some(!a0.is_empty() && !a2.is_empty());
        }
        if a1 == b"-o" {
            return Some(!a0.is_empty() || !a2.is_empty());
        }
        if a0 == b"!" {
            return self.eval2(a1, a2).map(|v| !v);
        }
        if a0 == b"(" && a2 == b")" {
            return Some(!a1.is_empty());
        }
        self.fail_arg(a1, "binary operator expected")
    }

    /// Mirrors bash's argument-count shortcuts for 0..=4 words, then falls
    /// back to the POSIX grammar (`!`, `( )`, `-a`, `-o`, primaries).
    fn eval_entry(&mut self) -> Option<bool> {
        let n = self.args.len();
        match n {
            0 => Some(false),
            1 => Some(!self.args[0].is_empty()),
            2 => {
                let (a0, a1) = (self.args[0], self.args[1]);
                self.eval2(a0, a1)
            }
            3 => {
                let (a0, a1, a2) = (self.args[0], self.args[1], self.args[2]);
                self.eval3(a0, a1, a2)
            }
            4 => {
                let (a0, a1, a2, a3) = (self.args[0], self.args[1], self.args[2], self.args[3]);
                if a0 == b"!" {
                    return self.eval3(a1, a2, a3).map(|v| !v);
                }
                if a0 == b"(" && a3 == b")" {
                    return self.eval2(a1, a2);
                }
                self.pos = 0;
                let v = self.parse_or()?;
                if self.pos < n {
                    return self.fail_msg("too many arguments");
                }
                Some(v)
            }
            _ => {
                self.pos = 0;
                let v = self.parse_or()?;
                if self.pos < n {
                    return self.fail_msg("too many arguments");
                }
                Some(v)
            }
        }
    }

    fn parse_or(&mut self) -> Option<bool> {
        let mut v = self.parse_and()?;
        while self.pos < self.args.len() && self.args[self.pos] == b"-o" {
            self.pos += 1;
            let r = self.parse_and()?;
            v = v || r;
        }
        Some(v)
    }

    fn parse_and(&mut self) -> Option<bool> {
        let mut v = self.parse_not()?;
        while self.pos < self.args.len() && self.args[self.pos] == b"-a" {
            self.pos += 1;
            let r = self.parse_not()?;
            v = v && r;
        }
        Some(v)
    }

    fn parse_not(&mut self) -> Option<bool> {
        if self.pos < self.args.len() && self.args[self.pos] == b"!" {
            self.pos += 1;
            let v = self.parse_not()?;
            return Some(!v);
        }
        self.parse_primary()
    }

    fn parse_primary(&mut self) -> Option<bool> {
        if self.pos >= self.args.len() {
            return self.fail_msg("argument expected");
        }
        let tok = self.args[self.pos];
        if tok == b"(" {
            if self.depth >= 16 {
                return self.fail_msg("expression too deep");
            }
            self.depth += 1;
            self.pos += 1;
            let v = self.parse_or()?;
            if self.pos >= self.args.len() || self.args[self.pos] != b")" {
                return self.fail_msg("')' expected");
            }
            self.pos += 1;
            self.depth -= 1;
            return Some(v);
        }
        /* `A OP B` first: `-n = -n` compares the two strings, it is not a
         * unary test on `=`, so the binary lookahead has to win. */
        if self.pos + 2 < self.args.len() && test_is_binary(self.args[self.pos + 1]) {
            let op = self.args[self.pos + 1];
            let rhs = self.args[self.pos + 2];
            self.pos += 3;
            return match test_apply_binary(tok, op, rhs) {
                Ok(v) => Some(v),
                Err(bad) => self.fail_arg(bad, "integer expected"),
            };
        }
        if test_is_unary(tok) {
            if self.pos + 1 >= self.args.len() {
                return self.fail_msg("argument expected");
            }
            let arg = self.args[self.pos + 1];
            self.pos += 2;
            let tty = self.out.is_tty();
            return Some(test_apply_unary(self.shell, tok, arg, tty));
        }
        /* Bare word: true when non-empty (one-argument rule). */
        self.pos += 1;
        Some(!tok.is_empty())
    }
}

fn test_run(shell: &mut Shell, args: &[&[u8]], prog: &str, out: &mut dyn Sink) -> i32 {
    let mut t = Tester {
        shell,
        args,
        pos: 0,
        prog,
        out,
        depth: 0,
    };
    match t.eval_entry() {
        Some(true) => 0,
        Some(false) => 1,
        None => 2,
    }
}

/// `test EXPR`: status 0 true, 1 false, 2 for a malformed expression (the
/// message says which operand was in the wrong place).
fn cmd_test(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let args = &cmd.argv[1..cmd.argc];
    test_run(shell, args, "test", out)
}

/// `[ EXPR ]`: identical to `test`, but the last argument must be `]`.
fn cmd_bracket(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    if cmd.argc < 2 || cmd.argv[cmd.argc - 1] != b"]" {
        puts(out, "[: missing ']'\n");
        return 2;
    }
    let args = &cmd.argv[1..cmd.argc - 1];
    test_run(shell, args, "[", out)
}

/* ---- eval --------------------------------------------------------------- */

const EVAL_LINE_MAX: usize = 512;
const EVAL_DEPTH_MAX: usize = 8;

/// `eval [--] [arg ...]`: join the arguments with single spaces and run the
/// result as a command line in this very shell, so assignments, `cd` and
/// `exit` inside it stick. `eval` used to be an unknown command (status
/// 127), which broke the common `cmd="ls /"; eval "$cmd"` pattern.
///
/// The joined line is capped at [`EVAL_LINE_MAX`] bytes and nesting at
/// [`EVAL_DEPTH_MAX`] levels; both report an error instead of truncating or
/// running out of stack.
fn cmd_eval(shell: &mut Shell, cmd: &Cmd, stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut k = 1usize;
    while k < cmd.argc {
        let a = cmd.argv[k];
        if a == b"--" {
            k += 1;
            break;
        }
        if a.len() > 1 && a[0] == b'-' {
            /* eval has no options, but a leading dash word is still an
             * option attempt rather than a command to execute: bash reports
             * the first option character and exits 2 instead of trying to
             * run `-x` (which used to fail as a missing command, status 127).
             * A lone `-` remains an ordinary operand. */
            let bad = if a[1] == b'-' { b'-' } else { a[1] };
            puts(out, "eval: -");
            putc(out, bad);
            puts(out, ": invalid option\neval: usage: eval [arg ...]\n");
            return 2;
        }
        break;
    }
    if k >= cmd.argc {
        return 0;
    }
    let mut line = [0u8; EVAL_LINE_MAX];
    let mut n = 0usize;
    for i in k..cmd.argc {
        if i > k {
            if n >= EVAL_LINE_MAX {
                puts(out, "eval: command too long\n");
                return 2;
            }
            line[n] = b' ';
            n += 1;
        }
        let a = cmd.argv[i];
        if n + a.len() > EVAL_LINE_MAX {
            puts(out, "eval: command too long\n");
            return 2;
        }
        line[n..n + a.len()].copy_from_slice(a);
        n += a.len();
    }
    if shell.eval_depth >= EVAL_DEPTH_MAX {
        puts(out, "eval: nesting too deep\n");
        return 1;
    }
    shell.eval_depth += 1;
    shell.trace_depth += 1;
    let rc = shell.run_line_inherit(&line[..n], out, stdin);
    shell.trace_depth -= 1;
    shell.eval_depth -= 1;
    rc
}

/* ---- : (colon) ---------------------------------------------------------- */

/// `: [args...]`: POSIX no-op. Expansions in the arguments already ran, so
/// it just succeeds: `: ${x:=default}` sets a default without running a
/// command, and an empty branch can be written `; :`. No arguments are
/// interpreted (not even `-x`).
fn cmd_colon(_shell: &mut Shell, _cmd: &Cmd, _stdin: &mut Stdin, _out: &mut dyn Sink) -> i32 {
    0
}

/* ---- read --------------------------------------------------------------- */

const READ_LINE_MAX: usize = 512;

fn read_is_ident(name: &[u8]) -> bool {
    if name.is_empty() {
        return false;
    }
    let f = name[0];
    if !(f == b'_' || f.is_ascii_alphabetic()) {
        return false;
    }
    for &b in &name[1..] {
        if !(b == b'_' || b.is_ascii_alphanumeric()) {
            return false;
        }
    }
    true
}

/// Parse the COUNT argument of `read -n`/`-N`, the way bash's `legal_number`
/// does for `intval`: decimal digits with an optional leading `+` or `-`, no
/// whitespace, no hex/octal prefix, no overflow past a C `int`, and a negative
/// value other than zero refused. `None` makes the caller report
/// `<arg>: invalid number` (or `invalid hex number` for a `0x` prefix).
fn read_count(s: &[u8]) -> Option<usize> {
    if s.is_empty() {
        return None;
    }
    let mut i = 0usize;
    let mut neg = false;
    if s[0] == b'+' || s[0] == b'-' {
        neg = s[0] == b'-';
        i = 1;
    }
    if i >= s.len() {
        return None;
    }
    let mut v: usize = 0;
    while i < s.len() {
        let b = s[i];
        if !b.is_ascii_digit() {
            return None;
        }
        v = v.checked_mul(10)?.checked_add((b - b'0') as usize)?;
        if v > 0x7fff_ffff {
            return None;
        }
        i += 1;
    }
    if neg && v != 0 {
        return None;
    }
    Some(v)
}

/// `read [-rs] [-d delim] [-n nchars] [-N nchars] [-p prompt] [--] [name ...]`: read
/// input from standard input and split it on the characters listed in `$IFS`
/// (unset means space/tab/newline, an empty value turns splitting off) into
/// the named variables; the last name takes the rest of the line (see the
/// splitting block below for the exact POSIX.2 rules). With no names the raw
/// line goes to `REPLY` unsplit.
/// Without `-r`, a backslash quotes the next byte and a backslash-newline
/// continues the line; `-r` keeps backslashes as data.
/// `-d delim` ends the line at the first byte of DELIM instead of newline
/// (an empty DELIM means NUL); `-n nchars` stops after nchars characters or
/// at the delimiter, whichever comes first; `-N nchars` reads exactly nchars
/// characters with no delimiter and no IFS splitting (all of it goes to the
/// first name); `-p prompt` writes the prompt to the output before reading;
/// `-s` is accepted as a no-op because nsh never echoes the input it reads. Characters are counted as UTF-8 sequences the way bash
/// counts them in a UTF-8 locale; NUL bytes in the input are skipped unless
/// NUL is the delimiter (bash's read.def). A count of 0 returns at once with
/// empty values, as bash 5.3 does.
///
/// Status is 0 when a delimiter (or the -n/-N count) was reached and 1 at
/// end of input (a partial final line is still assigned, as bash does).
/// Variable names are checked before anything is read; nsh stores at most
/// 16-byte names and 64-byte values, and both limits are reported instead
/// of truncating silently. probe461a~d.sh checked each rule against msys
/// bash 5.3.
fn cmd_read(shell: &mut Shell, cmd: &Cmd, stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut raw = false;
    let mut prompt: Option<&[u8]> = None;
    let mut delim = b'\n';
    let mut ignore_delim = false;
    let mut nlimit: Option<usize> = None;
    let mut k = 1usize;
    while k < cmd.argc {
        let a = cmd.argv[k];
        if a == b"--" {
            k += 1;
            break;
        }
        if a.len() > 1 && a[0] == b'-' && a != b"-" {
            let mut ci = 1usize;
            while ci < a.len() {
                let f = a[ci];
                ci += 1;
                match f {
                    b'r' => raw = true,
                    /* Never echoed by nsh, so there is nothing to silence. */
                    b's' => {}
                    b'd' | b'n' | b'N' | b'p' => {
                        /* The value is the rest of this word (`-d:`, `-n2`),
                         * or the next argument (`-d :`, `-n 3`). */
                        let val: &[u8] = if ci < a.len() {
                            let v = &a[ci..];
                            ci = a.len();
                            v
                        } else if k + 1 < cmd.argc {
                            k += 1;
                            cmd.argv[k]
                        } else {
                            puts(out, "read: -");
                            putc(out, f);
                            puts(out, ": option requires an argument\n");
                            puts(out, "read: usage: read [-rs] [-d delim] [-n nchars] [-N nchars] [-p prompt] [--] [name ...]\n");
                            return 2;
                        };
                        if f == b'd' {
                            delim = if val.is_empty() { 0 } else { val[0] };
                        } else if f == b'p' {
                            prompt = Some(val);
                        } else {
                            match read_count(val) {
                                Some(v) => {
                                    if f == b'N' {
                                        ignore_delim = true;
                                    }
                                    nlimit = Some(v);
                                }
                                None => {
                                    puts(out, "read: ");
                                    putb(out, val);
                                    puts(out, ": ");
                                    if val.len() >= 2 && val[0] == b'0' && (val[1] == b'x' || val[1] == b'X') {
                                        puts(out, "invalid hex number\n");
                                    } else {
                                        puts(out, "invalid number\n");
                                    }
                                    return 1;
                                }
                            }
                        }
                    }
                    _ => {
                        puts(out, "read: -");
                        putc(out, f);
                        puts(out, ": invalid option\n");
                        puts(out, "read: usage: read [-rs] [-d delim] [-n nchars] [-N nchars] [-p prompt] [--] [name ...]\n");
                        return 2;
                    }
                }
            }
            k += 1;
            continue;
        }
        break;
    }
    let no_names = k >= cmd.argc;
    let mut names: [&[u8]; MAX_ARGS] = [&[]; MAX_ARGS];
    let mut nn = 0usize;
    for i in k..cmd.argc {
        let name = cmd.argv[i];
        if !read_is_ident(name) {
            puts(out, "read: ");
            putb(out, name);
            puts(out, ": not a valid identifier\n");
            return 1;
        }
        if name.len() > 16 {
            puts(out, "read: ");
            putb(out, name);
            puts(out, ": name too long (max 16 bytes)\n");
            return 1;
        }
        names[nn] = name;
        nn += 1;
    }
    if no_names {
        names[0] = b"REPLY";
        nn = 1;
    }
    for i in 0..nn {
        if shell.is_var_readonly(names[i]) {
            puts(out, "nsh: ");
            putb(out, names[i]);
            puts(out, ": readonly variable\n");
            return 1;
        }
    }

    /* -p writes the prompt before any input is read, and only after the
     * option and name checks above have passed: bash reports a bad option or
     * identifier without printing the prompt. */
    if let Some(p) = prompt {
        out.write(p);
    }

    let delim_opt: Option<u8> = if ignore_delim { None } else { Some(delim) };
    let mut buf = [0u8; READ_LINE_MAX];
    let mut lit = [false; READ_LINE_MAX];
    let mut blen = 0usize;
    let mut got_delim = false;
    let mut at_eof = false;
    let mut nr = 0usize;
    let mut byte = [0u8; 1];
    /* `-n 0` / `-N 0`: bash 5.3 returns at once without reading, storing
     * empty values (probe461d z1~z5). */
    if nlimit != Some(0) {
        'outer: loop {
            if stdin.read(&mut byte) == 0 {
                at_eof = true;
                break;
            }
            let mut b = byte[0];
            let mut escaped = false;
            if b == b'\\' && !raw {
                if stdin.read(&mut byte) == 0 {
                    at_eof = true;
                    break;
                }
                if byte[0] == b'\n' {
                    continue;
                }
                b = byte[0];
                escaped = true;
            }
            if !escaped {
                if let Some(d) = delim_opt {
                    if b == d {
                        got_delim = true;
                        break;
                    }
                }
                /* read.def: `if (c == '\0' && delim != '\0') continue;` —
                 * NUL bytes are dropped unless NUL is the delimiter. */
                if b == 0 && delim_opt != Some(0) {
                    continue;
                }
            }
            if blen < READ_LINE_MAX {
                buf[blen] = b;
                lit[blen] = escaped;
                blen += 1;
            }
            /* A non-ASCII lead byte pulls its continuation bytes straight
             * from the input (bash's read_mbchar): the sequence is one
             * character for -n/-N and its tail is never a delimiter or an
             * escape byte. */
            let seq = utf8_seq_len(b).min(4);
            let mut got = 1usize;
            while got < seq {
                if stdin.read(&mut byte) == 0 {
                    at_eof = true;
                    break 'outer;
                }
                if blen < READ_LINE_MAX {
                    buf[blen] = byte[0];
                    lit[blen] = escaped;
                    blen += 1;
                }
                got += 1;
            }
            nr += 1;
            if let Some(lim) = nlimit {
                if nr >= lim {
                    break;
                }
            }
        }
    }
    /* The loop leaves only on the delimiter (success), at end of input
     * (status 1, partial text still assigned) or because -n/-N reached its
     * count (success). */
    let rc = if got_delim || nlimit == Some(0) {
        0
    } else if at_eof {
        1
    } else {
        0
    };

    if no_names {
        /* `read` with no names hands the whole line to REPLY, leading and
         * trailing blanks included (bash does not field-split it). */
        shell.set_var(b"REPLY", &buf[..blen]);
        return rc;
    }
    if ignore_delim {
        /* `-N` clears the IFS set in bash, so nothing is split: the whole
         * text goes to the first name and the rest are set empty. */
        shell.set_var(names[0], &buf[..blen]);
        for i in 1..nn {
            shell.set_var(names[i], b"");
        }
        return rc;
    }

    /* Field splitting with $IFS, following the POSIX.2 rules bash's `read`
     * implements (builtins/read.def + get_word_from_string): $IFS names the
     * delimiter characters (unset means " \t\n"; empty disables splitting).
     * Unescaped bytes in IFS split fields; a run of IFS whitespace
     * (space/tab/newline) is one delimiter; a non-blank IFS character is a
     * delimiter of its own and absorbs adjacent IFS blanks, so with IFS=' :'
     * the text " : " separates two fields while "::" leaves an empty one.
     * The last variable takes the rest of the line, except when the rest is
     * exactly one field followed only by delimiters: then that field alone
     * is assigned (`IFS=: read a b` on "x:y:" gives b=y). Trailing IFS
     * blanks are trimmed from the rest. Escaped bytes (`\:`) never split.
     * probe460b~f.sh checked each rule against msys bash 5.3. */
    let mut ifs_arr = [0u8; 64];
    let mut ifs_len = 0usize;
    if let Some(v) = shell.get_var(b"IFS") {
        let n = v.len().min(64);
        ifs_arr[..n].copy_from_slice(&v[..n]);
        ifs_len = n;
    } else {
        ifs_arr[..3].copy_from_slice(b" \t\n");
        ifs_len = 3;
    }
    let ifs = &ifs_arr[..ifs_len];
    let default_ifs = ifs == b" \t\n";
    /* Length of the delimiter character at POS (0 when not a delimiter): an
     * unescaped character that appears in IFS, matched at UTF-8 boundaries
     * so a multi-byte IFS character such as `中` works. */
    let sep_len_at = |pos: usize| -> usize {
        if pos >= blen || lit[pos] {
            return 0;
        }
        let l = utf8_seq_len(buf[pos]);
        if pos + l > blen {
            return 0;
        }
        let mut i = 0usize;
        while i < ifs.len() {
            let il = utf8_seq_len(ifs[i]);
            let end = (i + il).min(ifs.len());
            if end - i == l && ifs[i..end] == buf[pos..pos + l] {
                return l;
            }
            i += il;
        }
        0
    };
    let is_blank = |b: u8| -> bool { b == b' ' || b == b'\t' || b == b'\n' };
    /* Unescaped IFS whitespace at POS. */
    let blank_at = |pos: usize| -> bool { pos < blen && !lit[pos] && is_blank(buf[pos]) && ifs.contains(&buf[pos]) };
    /* get_word_from_string(): take one field starting at *POS and move *POS
     * past the field and its delimiter run. */
    let word_at = |pos: &mut usize| -> Option<(usize, usize)> {
        let mut p = *pos;
        if p >= blen {
            return None;
        }
        if default_ifs {
            while blank_at(p) {
                p += 1;
            }
            if p >= blen {
                *pos = p;
                return None;
            }
        }
        let start = p;
        while p < blen {
            if sep_len_at(p) != 0 {
                break;
            }
            let step = if lit[p] { 1 } else { utf8_seq_len(buf[p]).min(blen - p) };
            p += step;
        }
        let end = p;
        let whitesep = p < blen && is_blank(buf[p]);
        if p < blen {
            p += sep_len_at(p);
        }
        while blank_at(p) {
            p += 1;
        }
        if p < blen && whitesep && sep_len_at(p) != 0 && !is_blank(buf[p]) {
            p += sep_len_at(p);
            while blank_at(p) {
                p += 1;
            }
        }
        *pos = p;
        Some((start, end))
    };

    /* Leading IFS whitespace is not part of the first field. */
    let mut pos = 0usize;
    while blank_at(pos) {
        pos += 1;
    }
    let mut i = 0usize;
    while i + 1 < nn {
        if pos < blen {
            match word_at(&mut pos) {
                Some((s, e)) => shell.set_var(names[i], &buf[s..e]),
                None => shell.set_var(names[i], b""),
            }
        } else {
            shell.set_var(names[i], b"");
        }
        i += 1;
    }
    /* Last variable: the rest of the line, or the single field left when
     * nothing but a delimiter run follows it. */
    let mut last_start = pos;
    let mut last_end = blen;
    if pos < blen {
        let t1 = pos;
        let word = word_at(&mut pos);
        if pos >= blen {
            match word {
                Some((s, e)) => {
                    last_start = s;
                    last_end = e;
                }
                None => {
                    last_start = t1;
                    last_end = t1;
                }
            }
        } else {
            let mut e = blen;
            while e > t1 && is_blank(buf[e - 1]) && ifs.contains(&buf[e - 1]) {
                e -= 1;
            }
            last_start = t1;
            last_end = e;
        }
    }
    shell.set_var(names[nn - 1], &buf[last_start..last_end]);
    rc
}

/// Length in bytes of the UTF-8 sequence introduced by the lead byte `b`
/// (1 for an ASCII or malformed byte), used when walking `read` input and
/// `$IFS` character by character.
fn utf8_seq_len(b: u8) -> usize {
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

const TIMES_HELP: &[u8] = b"times: times\n    Display process times.\n    \n    Prints the accumulated user and system times for the shell and all of its\n    child processes.\n    \n    Exit Status:\n    Always succeeds.\n";

/// `times`: report shell and child CPU times. Novus has no per-process CPU
/// accounting, so both pairs are reported as zero in bash's `XmY.YYYs` form.
fn cmd_times(_shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut i = 1usize;
    let mut end_opts = false;
    while i < cmd.argc {
        let a = cmd.argv[i];
        if !end_opts && a == b"--" {
            end_opts = true;
            i += 1;
            continue;
        }
        if !end_opts && a.len() > 1 && a[0] == b'-' {
            if a == b"--help" {
                out.write(TIMES_HELP);
                return 2;
            }
            puts(out, "times: ");
            if a.starts_with(b"--") {
                puts(out, "--");
            } else {
                putb(out, a);
            }
            puts(out, ": invalid option\ntimes: usage: times\n");
            return 2;
        }
        i += 1;
    }
    out.write(b"0m0.000s 0m0.000s\n0m0.000s 0m0.000s\n");
    0
}

/* ---- source / . --------------------------------------------------------- */

const SOURCE_LINE_MAX: usize = 512;
const SOURCE_DEPTH_MAX: usize = 8;

fn source_ignorable(line: &[u8]) -> bool {
    let mut i = 0usize;
    while i < line.len() && (line[i] == b' ' || line[i] == b'\t' || line[i] == b'\r') {
        i += 1;
    }
    i >= line.len() || line[i] == b'#'
}

/// `source FILENAME [ARG...]` and its POSIX synonym `. FILENAME [ARG...]`:
/// read and execute commands from FILENAME in the current shell (variables,
/// `cd`, functions and `exit` stick), with `$1`... set to ARG... while the
/// file runs. Mirrors bash: without ARG..., positional parameters changed by
/// the script persist; with ARG..., they are restored when it returns.
fn cmd_source(shell: &mut Shell, cmd: &Cmd, stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let label: &[u8] = if cmd.argv[0] == b"." { b"." } else { b"source" };
    let mut k = 1usize;
    if k < cmd.argc && cmd.argv[k] == b"--" {
        k += 1;
    }
    if k >= cmd.argc {
        putb(out, label);
        puts(out, ": filename argument required\n");
        putb(out, label);
        puts(out, ": usage: ");
        putb(out, label);
        puts(out, " filename [arguments]\n");
        return 2;
    }
    let file = cmd.argv[k];
    k += 1;
    if file.is_empty() {
        puts(out, ": No such file or directory\n");
        return 1;
    }
    let mut absp = [0u8; PATH_MAX];
    let an = shell.abs_path(file, &mut absp);
    if an == 0 {
        putb(out, label);
        puts(out, ": ");
        putb(out, file);
        puts(out, ": File name too long\n");
        return 1;
    }
    let ap = to_str(&absp[..an]);
    if let Some(st) = fs::stat(ap) {
        if st.mode == fs::MODE_DIR {
            putb(out, label);
            puts(out, ": ");
            putb(out, file);
            puts(out, ": is a directory\n");
            return 1;
        }
    } else {
        putb(out, file);
        puts(out, ": No such file or directory\n");
        return 1;
    }
    let fd = match fs::open(ap, false) {
        Some(f) => f,
        None => {
            putb(out, label);
            puts(out, ": ");
            putb(out, file);
            puts(out, ": Permission denied\n");
            return 1;
        }
    };
    if shell.eval_depth >= SOURCE_DEPTH_MAX {
        fs::close(fd);
        putb(out, label);
        puts(out, ": nesting too deep\n");
        return 1;
    }
    let nargs = if cmd.argc > k { cmd.argc - k } else { 0 };
    let saved = if nargs > 0 {
        let s = shell.save_pos();
        let mut args: [&[u8]; MAX_ARGS] = [b""; MAX_ARGS];
        let take = nargs.min(MAX_ARGS);
        for i in 0..take {
            args[i] = cmd.argv[k + i];
        }
        shell.set_positional(&args[..take]);
        Some(s)
    } else {
        None
    };
    shell.eval_depth += 1;
    shell.source_depth += 1;
    shell.trace_depth += 1;
    let mut rc = 0i32;
    let mut buf = [0u8; fs::IO_MAX];
    let mut line = [0u8; SOURCE_LINE_MAX];
    let mut llen = 0usize;
    let mut overflow = false;
    let mut stop = false;
    loop {
        let r = fs::read(fd, &mut buf);
        if r < 0 {
            fs::close(fd);
            putb(out, label);
            puts(out, ": ");
            putb(out, file);
            puts(out, ": read error\n");
            rc = 1;
            break;
        }
        if r == 0 {
            break;
        }
        for &b in &buf[..r as usize] {
            if b == b'\n' {
                if overflow {
                    putb(out, label);
                    puts(out, ": line too long (limit 512 bytes)\n");
                    rc = 2;
                    stop = true;
                    break;
                }
                let mut end = llen;
                if end > 0 && line[end - 1] == b'\r' {
                    end -= 1;
                }
                if !source_ignorable(&line[..end]) {
                    rc = shell.run_line_inherit(&line[..end], out, stdin);
                    if shell.exit_code.is_some() {
                        stop = true;
                        break;
                    }
                    if let Some(code) = shell.return_req.take() {
                        rc = code;
                        stop = true;
                        break;
                    }
                }
                llen = 0;
                overflow = false;
            } else if llen < SOURCE_LINE_MAX {
                line[llen] = b;
                llen += 1;
            } else {
                overflow = true;
            }
        }
        if stop {
            break;
        }
    }
    if !stop {
        if overflow {
            putb(out, label);
            puts(out, ": line too long (limit 512 bytes)\n");
            rc = 2;
        } else if llen > 0 {
            let mut end = llen;
            if end > 0 && line[end - 1] == b'\r' {
                end -= 1;
            }
            if !source_ignorable(&line[..end]) {
                rc = shell.run_line_inherit(&line[..end], out, stdin);
                if let Some(code) = shell.return_req.take() {
                    rc = code;
                }
            }
        }
    }
    fs::close(fd);
    shell.trace_depth = shell.trace_depth.saturating_sub(1);
    shell.source_depth = shell.source_depth.saturating_sub(1);
    shell.eval_depth = shell.eval_depth.saturating_sub(1);
    if let Some(s) = saved {
        shell.restore_pos(s);
    }
    rc
}

/// `return [n]`: leave the current sourced script with status n (default:
/// the last command status). Only legal inside `source`/`.`; a top-level
/// `return` diagnoses like bash and does not unwind the shell.
fn cmd_return(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    if shell.source_depth == 0 {
        puts(out, "return: can only `return' from a function or sourced script\n");
        return 2;
    }
    let mut k = 1usize;
    if k < cmd.argc && cmd.argv[k] == b"--" {
        k += 1;
    }
    let rest = cmd.argc.saturating_sub(k);
    if rest > 1 {
        puts(out, "return: too many arguments\n");
        if shell.source_depth > 0 { shell.return_req = Some(1); }
        return 1;
    }
    let status = if rest == 0 {
        shell.last
    } else {
        let a = cmd.argv[k];
        let mut i = 0usize;
        let mut neg = false;
        if i < a.len() && (a[i] == b'+' || a[i] == b'-') {
            neg = a[i] == b'-';
            i += 1;
        }
        if i >= a.len() || !a[i..].iter().all(|b| b.is_ascii_digit()) {
            puts(out, "return: ");
            putb(out, a);
            puts(out, ": numeric argument required\n");
            if shell.source_depth > 0 { shell.return_req = Some(2); }
            return 2;
        }
        let mut v: i64 = 0;
        let mut overflow = false;
        for &b in &a[i..] {
            match v.checked_mul(10).and_then(|x| x.checked_add((b - b'0') as i64)) {
                Some(x) => v = x,
                None => { overflow = true; break; }
            }
        }
        let n = if overflow { 2 } else {
            let signed = if neg { v.wrapping_neg() } else { v };
            (signed % 256) as i32
        };
        n
    };
    shell.return_req = Some(status);
    status
}

const GETCONF_USAGE: &[u8] = b"Usage: getconf [OPTION]... NAME [PATHNAME]\nPrint the value of a system configuration variable.\n  --help     display this help and exit\n  --version  output version information and exit\n";

/// `getconf [NAME [PATHNAME]]`: the compile-time limits and POSIX revision
/// that scripts query to size buffers or select feature paths. Novus's nsh
/// knows its own constants (64-bit words, 4096-byte pages, 256-byte paths and
/// 56-byte directory entry names), so it reports those rather than guessing.
fn cmd_getconf(_shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut k = 1usize;
    while k < cmd.argc {
        let a = cmd.argv[k];
        if a == b"--" {
            k += 1;
            break;
        }
        if a == b"--help" {
            out.write(GETCONF_USAGE);
            return 0;
        }
        if a == b"--version" {
            puts(out, "getconf (Novus OS nsh) 1.0\n");
            return 0;
        }
        if a.len() > 1 && a[0] == b'-' {
            puts(out, "getconf: invalid option -- '");
            putc(out, a[1]);
            puts(out, "'\n");
            out.write(GETCONF_USAGE);
            return 2;
        }
        break;
    }
    if k >= cmd.argc {
        out.write(GETCONF_USAGE);
        return 2;
    }
    let name = cmd.argv[k];
    if k + 2 < cmd.argc {
        puts(out, "getconf: too many arguments\n");
        out.write(GETCONF_USAGE);
        return 2;
    }
    let val: Option<&[u8]> = match name {
        b"CHAR_BIT" => Some(b"8"),
        b"SCHAR_MIN" => Some(b"-128"),
        b"SCHAR_MAX" => Some(b"127"),
        b"UCHAR_MAX" => Some(b"255"),
        b"CHAR_MIN" => Some(b"-128"),
        b"CHAR_MAX" => Some(b"127"),
        b"SHRT_MIN" => Some(b"-32768"),
        b"SHRT_MAX" => Some(b"32767"),
        b"USHRT_MAX" => Some(b"65535"),
        b"INT_MIN" => Some(b"-2147483648"),
        b"INT_MAX" => Some(b"2147483647"),
        b"UINT_MAX" => Some(b"4294967295"),
        b"LONG_MIN" => Some(b"-9223372036854775808"),
        b"LONG_MAX" => Some(b"9223372036854775807"),
        b"ULONG_MAX" => Some(b"18446744073709551615"),
        b"LLONG_MIN" => Some(b"-9223372036854775808"),
        b"LLONG_MAX" => Some(b"9223372036854775807"),
        b"ULLONG_MAX" => Some(b"18446744073709551615"),
        b"LONG_BIT" => Some(b"64"),
        b"WORD_BIT" => Some(b"32"),
        b"PAGE_SIZE" => Some(b"4096"),
        b"PATH_MAX" => Some(b"256"),
        b"NAME_MAX" => Some(b"56"),
        b"_POSIX_VERSION" => Some(b"200809"),
        b"_POSIX2_VERSION" => Some(b"200809"),
        _ => None,
    };
    match val {
        Some(v) => {
            out.write(v);
            putc(out, b'\n');
            0
        }
        None => {
            puts(out, "getconf: Unrecognized variable '");
            putb(out, name);
            puts(out, "'\n");
            1
        }
    }
}

const BUILTINS: &[(&str, Bfn)] = &[
    ("unzip", cmd_unzip),
    ("unrar", cmd_unrar),
    ("7z", cmd_7z),
    ("un7z", cmd_un7z),
    ("tar", cmd_tar),
    ("untar", cmd_untar),
    ("extract", cmd_extract),
    ("cc", cmd_cc),
    ("c++", cmd_cc),
    ("gcc", cmd_cc),
    ("g++", cmd_cc),
    ("clang", cmd_cc),
    ("clang++", cmd_cc),
    ("version", cmd_version),
    ("--version", cmd_version),
    ("-V", cmd_version),
    ("ls", cmd_ls),
    ("cd", cmd_cd),
    ("pwd", cmd_pwd),
    ("cat", cmd_cat),
    ("echo", cmd_echo),
    ("printf", cmd_printf),
    ("mkdir", cmd_mkdir),
    ("rmdir", cmd_rmdir),
    ("rm", cmd_rm),
    ("cp", cmd_cp),
    ("mv", cmd_mv),
    ("ln", cmd_ln),
    ("stat", cmd_stat),
    ("env", cmd_env),
    ("export", cmd_export),
    ("unset", cmd_unset),
    ("readonly", cmd_readonly),
    ("clear", cmd_clear),
    ("help", cmd_help),
    ("man", cmd_man),
    ("dmesg", cmd_dmesg),
    ("journalctl", cmd_dmesg),
    ("seektest", cmd_seektest),
    ("iotest", cmd_iotest),
    ("hwinfo", cmd_hwinfo),
    ("memtest", cmd_memtest),
    ("forktest", cmd_forktest),
    ("tz", cmd_tz),
    ("date", cmd_date),
    ("ps", cmd_ps),
    ("kill", cmd_kill),
    ("awk", cmd_awk),
    ("bc", cmd_bc),
    ("dc", cmd_dc),
    ("grep", cmd_grep),
    ("find", cmd_find),
    ("history", cmd_history),
    ("hash", cmd_hash),
    ("true", cmd_true),
    ("false", cmd_false),
    (":", cmd_colon),
    ("test", cmd_test),
    ("[", cmd_bracket),
    ("eval", cmd_eval),
    ("read", cmd_read),
    ("exit", cmd_exit),
    ("set", cmd_set),
    ("shift", cmd_shift),
    ("whoami", cmd_whoami),
    ("id", cmd_id),
    ("uname", cmd_uname),
    ("realpath", cmd_realpath),
    ("readlink", cmd_readlink),
    ("mktemp", cmd_mktemp),
    ("which", cmd_which),
    ("type", cmd_type),
    ("command", cmd_command),
    ("builtin", cmd_builtin),
    ("source", cmd_source),
    (".", cmd_source),
    ("return", cmd_return),
    ("touch", cmd_touch),
    ("wc", cmd_wc),
    ("head", cmd_head),
    ("tail", cmd_tail),
    ("cut", cmd_cut),
    ("uniq", cmd_uniq),
    ("tr", cmd_tr),
    ("seq", cmd_seq),
    ("fold", cmd_fold),
    ("expand", cmd_expand),
    ("unexpand", cmd_unexpand),
    ("paste", cmd_paste),
    ("tee", cmd_tee),
    ("comm", cmd_comm),
    ("basename", cmd_basename),
    ("dirname", cmd_dirname),
    ("rev", cmd_rev),
    ("cksum", cmd_cksum),
    ("cmp", cmd_cmp),
    ("tac", cmd_tac),
    ("truncate", cmd_truncate),
    ("split", cmd_split),
    ("csplit", cmd_csplit),
    ("base64", cmd_base64),
    ("base32", cmd_base32),
    ("nl", cmd_nl),
    ("md5sum", cmd_md5sum),
    ("sha1sum", cmd_sha1sum),
    ("sha224sum", cmd_sha224sum),
    ("sha256sum", cmd_sha256sum),
    ("sha384sum", cmd_sha384sum),
    ("sha512sum", cmd_sha512sum),
    ("sha3sum", cmd_sha3sum),
    ("sort", cmd_sort),
    ("od", cmd_od),
    ("join", cmd_join),
    ("sed", cmd_sed),
    ("xargs", cmd_xargs),
    ("tree", cmd_tree),
    ("alias", cmd_alias),
    ("unalias", cmd_unalias),
    ("drives", cmd_drives),
    ("df", cmd_df),
    ("du", cmd_du),
    ("sleep", cmd_sleep),
    ("expr", cmd_expr),
    ("shuf", cmd_shuf),
    ("tsort", cmd_tsort),
    ("fmt", cmd_fmt),
    ("sum", cmd_sum),
    ("link", cmd_link),
    ("unlink", cmd_unlink),
    ("basenc", cmd_basenc),
    ("pathchk", cmd_pathchk),
    ("printenv", cmd_printenv),
    ("b2sum", cmd_b2sum),
    ("dd", cmd_dd),
    ("pr", cmd_pr),
    ("diff", cmd_diff),
    ("sdiff", cmd_sdiff),
    ("strings", cmd_strings),
    ("hostname", cmd_hostname),
    ("domainname", cmd_domainname),
    ("dnsdomainname", cmd_dnsdomainname),
    ("nisdomainname", cmd_nisdomainname),
    ("ypdomainname", cmd_ypdomainname),
    ("file", cmd_file),
    ("cal", cmd_cal),
    ("dircolors", cmd_dircolors),
    ("xxd", cmd_xxd),
    ("shred", cmd_shred),
    ("patch", cmd_patch),
    ("sync", cmd_sync),
    ("arch", cmd_arch),
    ("logname", cmd_logname),
    ("groups", cmd_groups),
    ("factor", cmd_factor),
    ("nproc", cmd_nproc),
    ("hostid", cmd_hostid),
    ("tty", cmd_tty),
    ("users", cmd_users),
    ("uptime", cmd_uptime),
    ("who", cmd_who),
    ("umask", cmd_umask),
    ("let", cmd_let),
    ("times", cmd_times),
    ("getopts", cmd_getopts),
    ("pushd", cmd_pushd),
    ("popd", cmd_popd),
    ("dirs", cmd_dirs),
    ("column", cmd_column),
    ("numfmt", cmd_numfmt),
    ("mount", cmd_mount),
    ("umount", cmd_umount),
    ("nuomi", cmd_nuomi),
    ("gfx3d", cmd_gfx3d),
    ("update", cmd_update),
    ("novusd", cmd_novusd),
    ("run", cmd_run),
    ("install", cmd_install),
    ("uninstall", cmd_uninstall),
    ("top", super::applets::cmd_top),
    ("ifconfig", super::applets::cmd_ifconfig),
    ("ping", super::applets::cmd_ping),
    ("netreq", super::applets::cmd_netreq),
    ("ftpd", super::applets::cmd_ftpd),
    ("smbd", super::applets::cmd_smbd),
    ("svcmgr", super::applets::cmd_svcmgr),
    ("service", super::applets::cmd_svcmgr),
    ("health", super::applets::cmd_health),
    ("getconf", cmd_getconf),
    /* BusyBox-style applets (apps/src/shell/applets.rs). */
    ("seq", super::applets::cmd_seq),
    ("sort", super::applets::cmd_sort),
    ("uniq", super::applets::cmd_uniq),
    ("cut", super::applets::cmd_cut),
    ("tr", super::applets::cmd_tr),
    ("tee", super::applets::cmd_tee),
    ("rev", super::applets::cmd_rev),
    ("nl", super::applets::cmd_nl),
    ("printf", super::applets::cmd_printf),
    ("base64", super::applets::cmd_base64),
    ("hexdump", super::applets::cmd_hexdump),
    ("sha256sum", super::applets::cmd_sha256sum),
    ("cmp", super::applets::cmd_cmp),
    ("basename", super::applets::cmd_basename),
    ("dirname", super::applets::cmd_dirname),
    ("du", super::applets::cmd_du),
    ("uname", super::applets::cmd_uname),
    ("hostname", super::applets::cmd_hostname),
    ("id", super::applets::cmd_id),
    ("uptime", super::applets::cmd_uptime),
    ("free", super::applets::cmd_free),
    ("sleep", super::applets::cmd_sleep),
    ("kill", super::applets::cmd_kill),
    ("reboot", super::applets::cmd_reboot),
    ("poweroff", super::applets::cmd_poweroff),
    ("shutdown", super::applets::cmd_shutdown),
    ("yes", super::applets::cmd_yes),
    ("test", super::applets::cmd_test),
    ("[", super::applets::cmd_test),
];
