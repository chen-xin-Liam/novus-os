//! `link` and `unlink`: POSIX hard-link creation and single-name removal.
//!
//! Unlike `ln` (which accepts directory destinations and several operands),
//! `link FILE1 FILE2` is the bare link(2) wrapper and `unlink FILE` removes
//! exactly one name.  Both follow GNU diagnostics, including the `Try --help`
//! hints for operand and option errors and `cannot create link 'DST' to
//! 'SRC': <strerror>` / `cannot unlink 'FILE': <strerror>` failure lines.
//! `link` rejects directories and existing destinations before calling the
//! FS so the message is the GNU errno text rather than a generic VFS code.

use super::{to_str, Cmd, Sink, Shell, Stdin, MAX_ARGS, PATH_MAX};
use crate::fs;
use crate::sys;

const LINK_TRY: &[u8] = b"Try 'link --help' for more information.\n";
const UNLINK_TRY: &[u8] = b"Try 'unlink --help' for more information.\n";
const LINK_HELP: &[u8] = b"Usage: link FILE1 FILE2\n  or:  link OPTION\nCall the link function to create a link named FILE2 to an existing FILE1.\n\n      --help     display this help and exit\n      --version  output version information and exit\n\nGNU coreutils online help: <https://www.gnu.org/software/coreutils/>\nReport any translation bugs to <https://translationproject.org/team/>\nFull documentation <https://www.gnu.org/software/coreutils/link>\nor available locally via: info '(coreutils) link invocation'\n";
const UNLINK_HELP: &[u8] = b"Usage: unlink FILE\n  or:  unlink OPTION\nCall the unlink function to remove the specified FILE.\n\n      --help     display this help and exit\n      --version  output version information and exit\n\nGNU coreutils online help: <https://www.gnu.org/software/coreutils/>\nReport any translation bugs to <https://translationproject.org/team/>\nFull documentation <https://www.gnu.org/software/coreutils/unlink>\nor available locally via: info '(coreutils) unlink invocation'\n";

fn puts(out: &mut dyn Sink, s: &str) {
    out.write(s.as_bytes());
}

fn putb(out: &mut dyn Sink, b: &[u8]) {
    out.write(b);
}

/// GNU/POSIX strerror wording for the service error codes nsh can return.
fn errno_text(code: i64) -> &'static str {
    match code {
        sys::SVC_EINVAL => "Invalid argument",
        sys::SVC_EACCES => "Permission denied",
        sys::SVC_EPERM => "Operation not permitted",
        sys::SVC_EBUSY => "Device or resource busy",
        sys::SVC_ENOSPC => "No space left on device",
        sys::SVC_EEXIST => "File exists",
        sys::SVC_ENOENT => "No such file or directory",
        sys::SVC_EFBIG => "File too large",
        sys::SVC_ENOTSUP => "Operation not supported",
        sys::SVC_ELOOP => "Too many levels of symbolic links",
        sys::SVC_ENAMETOOLONG => "File name too long",
        sys::SVC_ENOTDIR => "Not a directory",
        sys::SVC_EISDIR => "Is a directory",
        sys::SVC_EXDEV => "Invalid cross-device link",
        sys::SVC_ENOTEMPTY => "Directory not empty",
        sys::SVC_EIO => "Input/output error",
        sys::SVC_EMFILE => "Too many open files",
        sys::SVC_EROFS => "Read-only file system",
        /* Generic failure from the VFS/back end: the common Linux cause for
           link(2) refusing here is a directory source or protected target. */
        _ => "Operation not permitted",
    }
}

fn fail_link(out: &mut dyn Sink, dst: &[u8], src: &[u8], msg: &str) -> i32 {
    puts(out, "link: cannot create link '");
    putb(out, dst);
    puts(out, "' to '");
    putb(out, src);
    puts(out, "': ");
    puts(out, msg);
    puts(out, "\n");
    1
}

fn fail_unlink(out: &mut dyn Sink, name: &[u8], msg: &str) -> i32 {
    puts(out, "unlink: cannot unlink '");
    putb(out, name);
    puts(out, "': ");
    puts(out, msg);
    puts(out, "\n");
    1
}

/// True when the operand ends in `/`, `/.`, or `/..` (ignoring extra trailing
/// slashes).  Path normalization strips those before the syscall, but the
/// kernel uses them to reject linking/unlinking a non-directory.
fn trailing_slash(name: &[u8]) -> bool {
    if name.is_empty() {
        return false;
    }
    let mut end = name.len();
    let mut saw_slash = false;
    while end > 0 && name[end - 1] == b'/' {
        end -= 1;
        saw_slash = true;
    }
    if saw_slash {
        return true;
    }
    name.ends_with(b"/.") || name.ends_with(b"/..")
}

/// Parent of an absolute, normalized path.  Always returns a slice starting
/// with '/'; root's parent is root.
fn parent_of(abs: &[u8]) -> &[u8] {
    let mut end = abs.len();
    while end > 1 && abs[end - 1] == b'/' {
        end -= 1;
    }
    let mut i = end;
    while i > 1 && abs[i - 1] != b'/' {
        i -= 1;
    }
    if i <= 1 {
        b"/"
    } else {
        &abs[..i - 1]
    }
}

fn resolve(shell: &Shell, name: &[u8]) -> ([u8; PATH_MAX], usize) {
    let mut abs = [0u8; PATH_MAX];
    let n = shell.abs_path(name, &mut abs);
    (abs, n)
}

enum ParseResult {
    Ops(usize),
    Help,
    Error,
}

fn parse_common<'a>(
    cmd: &Cmd<'a>,
    out: &mut dyn Sink,
    prog: &str,
    try_msg: &[u8],
    help: &[u8],
    version: &str,
    operands: &mut [&'a [u8]; MAX_ARGS],
) -> ParseResult {
    let mut nops = 0usize;
    let mut only = false;
    let mut i = 1usize;
    while i < cmd.argc {
        let a = cmd.argv[i];
        if !only && a == b"--" {
            only = true;
            i += 1;
            continue;
        }
        if !only && a.len() > 2 && a[0] == b'-' && a[1] == b'-' {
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
                puts(out, prog);
                puts(out, ": unrecognized option '");
                putb(out, a);
                puts(out, "'\n");
                out.write(try_msg);
                return ParseResult::Error;
            }
            if count > 1 {
                puts(out, prog);
                puts(out, ": option '");
                putb(out, a);
                puts(out, "' is ambiguous; possibilities: '--help' '--version'\n");
                out.write(try_msg);
                return ParseResult::Error;
            }
            if eq.is_some() {
                puts(out, prog);
                puts(out, ": option '--");
                putb(out, name);
                puts(out, "' doesn't allow an argument\n");
                out.write(try_msg);
                return ParseResult::Error;
            }
            if name == b"help" {
                out.write(help);
                return ParseResult::Help;
            }
            puts(out, version);
            return ParseResult::Help;
        }
        if !only && a.len() > 1 && a[0] == b'-' {
            puts(out, prog);
            puts(out, ": invalid option -- '");
            out.write(&[a[1]]);
            puts(out, "'\n");
            out.write(try_msg);
            return ParseResult::Error;
        }
        if nops < MAX_ARGS {
            operands[nops] = a;
            nops += 1;
        }
        i += 1;
    }
    ParseResult::Ops(nops)
}

pub(super) fn cmd_link(
    shell: &mut Shell,
    cmd: &Cmd,
    _stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    let mut operands: [&[u8]; MAX_ARGS] = [b""; MAX_ARGS];
    let nops = match parse_common(
        cmd,
        out,
        "link",
        LINK_TRY,
        LINK_HELP,
        "link (Novus OS nsh) 1.0\n",
        &mut operands,
    ) {
        ParseResult::Ops(n) => n,
        ParseResult::Help => return 0,
        ParseResult::Error => return 1,
    };
    if nops == 0 {
        puts(out, "link: missing operand\n");
        out.write(LINK_TRY);
        return 1;
    }
    if nops == 1 {
        puts(out, "link: missing operand after '");
        putb(out, operands[0]);
        puts(out, "'\n");
        out.write(LINK_TRY);
        return 1;
    }
    if nops > 2 {
        puts(out, "link: extra operand '");
        putb(out, operands[2]);
        puts(out, "'\n");
        out.write(LINK_TRY);
        return 1;
    }
    let src = operands[0];
    let dst = operands[1];

    let (sabs, sn) = resolve(shell, src);
    if sn == 0 {
        return fail_link(out, dst, src, "No such file or directory");
    }
    let sap = to_str(&sabs[..sn]);
    let src_dir = match fs::stat(sap) {
        None => return fail_link(out, dst, src, "No such file or directory"),
        Some(st) if st.mode == fs::MODE_DIR => true,
        Some(_) => false,
    };

    /* GNU link(1) checks an existing LINK_NAME before it rejects a
     * directory TARGET as EPERM, so `link dir existing` says "File exists"
     * while `link missing existing` still reports the missing source. */
    let (dabs, dn) = resolve(shell, dst);
    if dn == 0 {
        return fail_link(out, dst, src, "No such file or directory");
    }
    let dap = to_str(&dabs[..dn]);
    if fs::stat(dap).is_some() {
        return fail_link(out, dst, src, "File exists");
    }
    if src_dir {
        return fail_link(out, dst, src, "Operation not permitted");
    }
    if trailing_slash(src) {
        return fail_link(out, dst, src, "Not a directory");
    }
    if trailing_slash(dst) {
        return fail_link(out, dst, src, "No such file or directory");
    }
    /* Check the destination directory so a missing parent or file-as-parent
       reports GNU's errno wording instead of a generic backend failure. */
    let parent = parent_of(&dabs[..dn]);
    let pap = to_str(parent);
    match fs::stat(pap) {
        None => return fail_link(out, dst, src, "No such file or directory"),
        Some(st) if st.mode != fs::MODE_DIR => {
            return fail_link(out, dst, src, "Not a directory")
        }
        Some(_) => {}
    }

    let rc = fs::link(sap, dap);
    if rc == 0 {
        0
    } else {
        fail_link(out, dst, src, errno_text(rc))
    }
}

pub(super) fn cmd_unlink(
    shell: &mut Shell,
    cmd: &Cmd,
    _stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    let mut operands: [&[u8]; MAX_ARGS] = [b""; MAX_ARGS];
    let nops = match parse_common(
        cmd,
        out,
        "unlink",
        UNLINK_TRY,
        UNLINK_HELP,
        "unlink (Novus OS nsh) 1.0\n",
        &mut operands,
    ) {
        ParseResult::Ops(n) => n,
        ParseResult::Help => return 0,
        ParseResult::Error => return 1,
    };
    if nops == 0 {
        puts(out, "unlink: missing operand\n");
        out.write(UNLINK_TRY);
        return 1;
    }
    if nops > 1 {
        puts(out, "unlink: extra operand '");
        putb(out, operands[1]);
        puts(out, "'\n");
        out.write(UNLINK_TRY);
        return 1;
    }
    let name = operands[0];
    if name.is_empty() {
        return fail_unlink(out, name, "No such file or directory");
    }
    let (abs, an) = resolve(shell, name);
    if an == 0 {
        return fail_unlink(out, name, "No such file or directory");
    }
    let ap = to_str(&abs[..an]);
    match fs::stat(ap) {
        None => {
            let parent = parent_of(&abs[..an]);
            if let Some(st) = fs::stat(to_str(parent)) {
                if st.mode != fs::MODE_DIR {
                    return fail_unlink(out, name, "Not a directory");
                }
            }
            return fail_unlink(out, name, "No such file or directory");
        }
        Some(st) if st.mode == fs::MODE_DIR => {
            return fail_unlink(out, name, "Is a directory")
        }
        Some(_) => {}
    }
    if trailing_slash(name) {
        return fail_unlink(out, name, "Not a directory");
    }
    let rc = fs::unlink_code(ap);
    if rc == 0 {
        0
    } else {
        fail_unlink(out, name, errno_text(rc))
    }
}
