//! `nsh perm` - inspect and manage the unified runtime permission system.
//!
//! Subcommands:
//!   perm [status]                    show this session's file/network/camera state
//!   perm request <kind> [reason...]  ask for a permission (raises the unified dialog)
//!   perm list                        list remembered "always" policy entries
//!   perm reset [app|*]               forget remembered permissions (default all)

use super::{Cmd, Sink, Shell, Stdin};
use crate::perm;
use crate::perm_dialog;
use crate::sys;

const HELP: &str = "Usage: perm [status]\n\
       perm request <file|network|camera> [reason...]\n\
       perm list\n\
       perm reset [app|*]\n\
       perm --help | --version\n\
\n\
Inspect and manage the unified permission dialog (file, network, camera).\n\
A plain `perm` prints the same view as `perm status`. `permissions` is an\n\
alias for `perm`.\n";

const VERSION: &str = "perm (Novus OS nsh) 1.0\n";

fn arg_str(b: &[u8]) -> &str {
    core::str::from_utf8(b).unwrap_or("")
}

fn put(out: &mut dyn Sink, s: &str) {
    out.write(s.as_bytes());
}

fn state_name(state: u8) -> &'static str {
    perm_dialog::state_text(state, false).1
}

fn err_text(rc: i64) -> &'static str {
    match rc {
        sys::SVC_EACCES => "denied",
        sys::SVC_ETIMEDOUT => "timed out",
        sys::SVC_EINVAL => "invalid argument",
        sys::SVC_EPERM => "not permitted (administrator capability required)",
        sys::SVC_ENOENT => "not found",
        _ => "failed",
    }
}

pub fn cmd_perm(_shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let mut first = 1usize;
    while first < cmd.argc && arg_str(cmd.argv[first]).is_empty() {
        first += 1;
    }
    if first >= cmd.argc {
        return show_status(out);
    }
    let sub = arg_str(cmd.argv[first]);
    match sub {
        "-h" | "--help" => {
            put(out, HELP);
            0
        }
        "-V" | "--version" => {
            put(out, VERSION);
            0
        }
        "status" => show_status(out),
        "request" | "req" => {
            if first + 1 >= cmd.argc {
                out.write_err(b"perm: request needs a permission: file, network or camera\n");
                return 2;
            }
            let kind = arg_str(cmd.argv[first + 1]);
            let Some(bit) = perm::parse_kind(kind) else {
                out.write_err(b"perm: unknown permission (use file, network or camera)\n");
                return 2;
            };
            let mut reason = [0u8; 63];
            let mut rn = 0usize;
            let mut i = first + 2;
            while i < cmd.argc {
                let a = cmd.argv[i];
                if rn > 0 && rn < reason.len() {
                    reason[rn] = b' ';
                    rn += 1;
                }
                let mut j = 0usize;
                while j < a.len() && rn < reason.len() {
                    reason[rn] = a[j];
                    rn += 1;
                    j += 1;
                }
                i += 1;
            }
            let r = core::str::from_utf8(&reason[..rn]).unwrap_or("");
            match perm::request(bit, r) {
                Ok(()) => {
                    let mut line = [0u8; 96];
                    let mut n = 0usize;
                    for &b in b"perm: granted " {
                        line[n] = b;
                        n += 1;
                    }
                    for &b in perm::kind_name(bit).as_bytes() {
                        line[n] = b;
                        n += 1;
                    }
                    line[n] = b'\n';
                    n += 1;
                    out.write(&line[..n]);
                    0
                }
                Err(rc) => {
                    let mut msg = [0u8; 128];
                    let mut n = 0usize;
                    for &b in b"perm: " {
                        msg[n] = b;
                        n += 1;
                    }
                    for &b in perm::kind_name(bit).as_bytes() {
                        msg[n] = b;
                        n += 1;
                    }
                    for &b in b" request " {
                        msg[n] = b;
                        n += 1;
                    }
                    for &b in err_text(rc).as_bytes() {
                        if n + 1 < msg.len() {
                            msg[n] = b;
                            n += 1;
                        }
                    }
                    msg[n] = b'\n';
                    n += 1;
                    out.write_err(&msg[..n]);
                    1
                }
            }
        }
        "list" | "ls" => {
            let mut idx = 0u32;
            let mut shown = 0u32;
            loop {
                let mut e = perm::Entry::zeroed();
                match perm::list(idx, &mut e) {
                    Ok(true) => {
                        let mut line = [0u8; 128];
                        let mut n = 0usize;
                        for &b in e.app_str().as_bytes() {
                            if n + 24 < line.len() {
                                line[n] = b;
                                n += 1;
                            }
                        }
                        while n < 20 {
                            line[n] = b' ';
                            n += 1;
                        }
                        for &b in b"file=" {
                            line[n] = b;
                            n += 1;
                        }
                        for &b in state_name(e.state[0]).as_bytes() {
                            line[n] = b;
                            n += 1;
                        }
                        for &b in b" net=" {
                            line[n] = b;
                            n += 1;
                        }
                        for &b in state_name(e.state[1]).as_bytes() {
                            line[n] = b;
                            n += 1;
                        }
                        for &b in b" cam=" {
                            line[n] = b;
                            n += 1;
                        }
                        for &b in state_name(e.state[2]).as_bytes() {
                            line[n] = b;
                            n += 1;
                        }
                        line[n] = b'\n';
                        n += 1;
                        out.write(&line[..n]);
                        shown += 1;
                        idx += 1;
                    }
                    Ok(false) => break,
                    Err(rc) => {
                        out.write_err(b"perm: list ");
                        out.write_err(err_text(rc).as_bytes());
                        out.write_err(b"\n");
                        return 1;
                    }
                }
            }
            if shown == 0 {
                put(out, "perm: no remembered permissions\n");
            }
            0
        }
        "reset" | "revoke" | "clear" => {
            let app = if first + 1 < cmd.argc {
                arg_str(cmd.argv[first + 1])
            } else {
                "*"
            };
            let app = if app == "all" { "*" } else { app };
            match perm::revoke(app) {
                Ok(n) => {
                    let mut line = [0u8; 64];
                    let mut k = 0usize;
                    for &b in b"perm: revoked " {
                        line[k] = b;
                        k += 1;
                    }
                    let mut digits = [0u8; 10];
                    let mut d = 0usize;
                    let mut v = n;
                    loop {
                        digits[d] = b'0' + (v % 10) as u8;
                        d += 1;
                        v /= 10;
                        if v == 0 {
                            break;
                        }
                    }
                    while d > 0 {
                        d -= 1;
                        line[k] = digits[d];
                        k += 1;
                    }
                    for &b in b" permission(s)\n" {
                        line[k] = b;
                        k += 1;
                    }
                    out.write(&line[..k]);
                    0
                }
                Err(rc) => {
                    out.write_err(b"perm: reset ");
                    out.write_err(err_text(rc).as_bytes());
                    out.write_err(b"\n");
                    1
                }
            }
        }
        other => {
            let _ = other;
            out.write_err(b"perm: unknown subcommand (try perm --help)\n");
            2
        }
    }
}

fn show_status(out: &mut dyn Sink) -> i32 {
    match perm::status() {
        Ok(st) => {
            put(out, "Permissions for this session:\n");
            put(out, if st.is_trusted() {
                "  trusted : yes (system component)\n"
            } else {
                "  trusted : no\n"
            });
            let mut i = 0usize;
            while i < perm::PERM_KIND_COUNT {
                let bit = perm_dialog::bit_at(i);
                let s = st.state_of(i);
                let name = if st.is_trusted() && s == perm::STATE_ASK {
                    "system"
                } else {
                    state_name(s)
                };
                put(out, match i {
                    0 => "  file    : ",
                    1 => "  network : ",
                    _ => "  camera  : ",
                });
                put(out, name);
                put(out, "\n");
                i += 1;
            }
            0
        }
        Err(rc) => {
            out.write_err(b"perm: status ");
            out.write_err(err_text(rc).as_bytes());
            out.write_err(b"\n");
            1
        }
    }
}
