//! `netspeed` — network speed test: public latency/loss, LAN throughput,
//! and persisted measurement history (nsh built-in).

use super::{Cmd, Shell, Sink, Stdin};
use crate::netspeed::{self, SpeedRecord};
use crate::netspeed_fs::{self, SysNetIo};

fn puts(out: &mut dyn Sink, s: &str) {
    out.write(s.as_bytes());
}

fn usage(out: &mut dyn Sink) {
    puts(out, "Usage: netspeed COMMAND [OPTIONS]\n\
        Network speed test: public latency/packet loss and LAN bandwidth.\n\
        netspeed ping [HOST] [--port P] [--count N] [--timeout MS] [--tcp]\n\
        \x20   UDP DNS probe by default (223.5.5.5:53); --tcp sends HTTP HEAD.\n\
        netspeed lan --host HOST [--port P] [--path PATH] [--seconds N]\n\
        \x20             [--timeout MS] [--upload]\n\
        \x20   LAN/NAS HTTP throughput (download GET; --upload POST blocks).\n\
        netspeed history [LIMIT]    show saved records, newest first (1-32)\n\
        netspeed clear              remove saved records\n\
        netspeed --help | --version\n\
        History is saved to /Novus/var/netspeed/history.tsv (latest 32 kept).\n");
}

fn put_num(out: &mut dyn Sink, v: u64) {
    let mut b = [0u8; 24];
    let mut p = 0usize;
    if netspeed::put_u64(&mut b, &mut p, v) {
        out.write(&b[..p]);
    }
}

fn valid_host(host: &[u8]) -> bool {
    if host.is_empty() || host.len() >= 64 {
        return false;
    }
    for &c in host {
        if !(c.is_ascii_alphanumeric() || c == b'.' || c == b'-' || c == b'_') {
            return false;
        }
    }
    true
}

fn valid_path(path: &[u8]) -> bool {
    if path.is_empty() || path.len() > 96 {
        return false;
    }
    for &c in path {
        if c <= 0x20 || c >= 0x7f {
            return false;
        }
    }
    true
}

fn parse_u32(s: &[u8]) -> Option<u32> {
    if s.is_empty() || s.len() > 10 {
        return None;
    }
    let mut v: u32 = 0;
    for &c in s {
        if !c.is_ascii_digit() {
            return None;
        }
        v = v.checked_mul(10)?.checked_add((c - b'0') as u32)?;
    }
    Some(v)
}

fn opt_value<'a>(arg: &'a [u8], name: &[u8]) -> Option<&'a [u8]> {
    let n = name.len();
    if arg.len() > n + 1 && &arg[..n] == name && arg[n] == b'=' {
        Some(&arg[n + 1..])
    } else {
        None
    }
}

fn stamp_now() -> [u8; netspeed::STAMP_LEN] {
    netspeed_fs::current_stamp()
}

fn print_summary(out: &mut dyn Sink, rec: &SpeedRecord) -> bool {
    let mut buf = [0u8; 512];
    let n = if rec.kind == netspeed::KIND_LATENCY {
        netspeed::format_latency_summary(rec, &mut buf)
    } else {
        netspeed::format_lan_summary(rec, &mut buf)
    };
    if n == 0 {
        return false;
    }
    puts(out, "netspeed: ");
    out.write(&buf[..n]);
    puts(out, "\n");
    true
}

fn save_and_report(out: &mut dyn Sink, rec: &SpeedRecord) {
    match netspeed_fs::save_record(rec) {
        Ok(n) => {
            puts(out, "netspeed: record saved to /Novus/var/netspeed/history.tsv (");
            put_num(out, n as u64);
            puts(out, " bytes)\n");
        }
        Err(e) => {
            puts(out, "netspeed: warning: could not save record (error ");
            if e < 0 {
                puts(out, "-");
                put_num(out, (-e) as u64);
            } else {
                put_num(out, e as u64);
            }
            puts(out, ")\n");
        }
    }
}

fn want_help(args: &[&[u8]]) -> bool {
    args.iter().any(|a| *a == b"--help" || *a == b"-h" || *a == b"help")
}

fn cmd_ping(out: &mut dyn Sink, args: &[&[u8]]) -> i32 {
    if want_help(args) {
        super::cmds::help_print_topic(b"netspeed", out);
        return 0;
    }
    let mut host: &[u8] = netspeed::DEFAULT_LATENCY_HOST;
    let mut port: u32 = netspeed::DEFAULT_LATENCY_PORT as u32;
    let mut port_set = false;
    let mut count: u32 = netspeed::DEFAULT_LATENCY_COUNT as u32;
    let mut timeout: u32 = netspeed::DEFAULT_LATENCY_TIMEOUT_MS;
    let mut tcp = false;
    let mut positional = 0u32;
    let mut i = 0usize;
    while i < args.len() {
        let a = args[i];
        if a == b"--tcp" {
            tcp = true;
        } else if a == b"--udp" {
            tcp = false;
        } else if let Some(v) = opt_value(a, b"--port") {
            let Some(p) = parse_u32(v) else { puts(out, "netspeed: invalid --port\n"); return 2 };
            port = p;
            port_set = true;
        } else if a == b"--port" {
            i += 1;
            if i >= args.len() { puts(out, "netspeed: missing --port value\n"); return 2; }
            let Some(p) = parse_u32(args[i]) else { puts(out, "netspeed: invalid --port\n"); return 2 };
            port = p;
            port_set = true;
        } else if let Some(v) = opt_value(a, b"--count") {
            let Some(c) = parse_u32(v) else { puts(out, "netspeed: invalid --count\n"); return 2 };
            count = c;
        } else if a == b"--count" {
            i += 1;
            if i >= args.len() { puts(out, "netspeed: missing --count value\n"); return 2; }
            let Some(c) = parse_u32(args[i]) else { puts(out, "netspeed: invalid --count\n"); return 2 };
            count = c;
        } else if let Some(v) = opt_value(a, b"--timeout") {
            let Some(t) = parse_u32(v) else { puts(out, "netspeed: invalid --timeout\n"); return 2 };
            timeout = t;
        } else if a == b"--timeout" {
            i += 1;
            if i >= args.len() { puts(out, "netspeed: missing --timeout value\n"); return 2; }
            let Some(t) = parse_u32(args[i]) else { puts(out, "netspeed: invalid --timeout\n"); return 2 };
            timeout = t;
        } else if let Some(v) = opt_value(a, b"--host") {
            host = v;
        } else if a == b"--host" {
            i += 1;
            if i >= args.len() { puts(out, "netspeed: missing --host value\n"); return 2; }
            host = args[i];
        } else if a.starts_with(b"-") {
            puts(out, "netspeed: unknown option for ping\n");
            return 2;
        } else if positional == 0 {
            host = a;
            positional += 1;
        } else {
            puts(out, "netspeed: unexpected argument\n");
            return 2;
        }
        i += 1;
    }
    if !valid_host(host) {
        puts(out, "netspeed: invalid host (1-63 letters, digits, '.', '-', '_')\n");
        return 2;
    }
    if port == 0 || port > 65535 {
        puts(out, "netspeed: port must be 1-65535\n");
        return 2;
    }
    if count == 0 || count > 20 {
        puts(out, "netspeed: count must be 1-20\n");
        return 2;
    }
    if timeout < 100 || timeout > 30000 {
        puts(out, "netspeed: timeout must be 100-30000 ms\n");
        return 2;
    }
    if tcp && !port_set {
        port = 80;
    }
    let stamp = stamp_now();
    let mut io = SysNetIo;
    let rec = netspeed::run_latency(&mut io, host, port as u16, count as u16,
                                    timeout, tcp, &stamp);
    print_summary(out, &rec);
    save_and_report(out, &rec);
    if rec.received == 0 {
        puts(out, "netspeed: no replies (100% packet loss or unreachable)\n");
        1
    } else {
        0
    }
}

fn cmd_lan(out: &mut dyn Sink, args: &[&[u8]]) -> i32 {
    if want_help(args) {
        super::cmds::help_print_topic(b"netspeed", out);
        return 0;
    }
    let mut host: Option<&[u8]> = None;
    let mut port: u32 = netspeed::DEFAULT_LAN_PORT as u32;
    let mut path: &[u8] = b"/";
    let mut seconds: u32 = netspeed::DEFAULT_LAN_SECONDS;
    let mut timeout: u32 = netspeed::DEFAULT_LAN_TIMEOUT_MS;
    let mut upload = false;
    let mut positional = 0u32;
    let mut i = 0usize;
    while i < args.len() {
        let a = args[i];
        if a == b"--upload" || a == b"--post" {
            upload = true;
        } else if let Some(v) = opt_value(a, b"--host") {
            host = Some(v);
        } else if a == b"--host" {
            i += 1;
            if i >= args.len() { puts(out, "netspeed: missing --host value\n"); return 2; }
            host = Some(args[i]);
        } else if let Some(v) = opt_value(a, b"--port") {
            let Some(p) = parse_u32(v) else { puts(out, "netspeed: invalid --port\n"); return 2 };
            port = p;
        } else if a == b"--port" {
            i += 1;
            if i >= args.len() { puts(out, "netspeed: missing --port value\n"); return 2; }
            let Some(p) = parse_u32(args[i]) else { puts(out, "netspeed: invalid --port\n"); return 2 };
            port = p;
        } else if let Some(v) = opt_value(a, b"--path") {
            path = v;
        } else if a == b"--path" {
            i += 1;
            if i >= args.len() { puts(out, "netspeed: missing --path value\n"); return 2; }
            path = args[i];
        } else if let Some(v) = opt_value(a, b"--seconds") {
            let Some(s) = parse_u32(v) else { puts(out, "netspeed: invalid --seconds\n"); return 2 };
            seconds = s;
        } else if a == b"--seconds" {
            i += 1;
            if i >= args.len() { puts(out, "netspeed: missing --seconds value\n"); return 2; }
            let Some(s) = parse_u32(args[i]) else { puts(out, "netspeed: invalid --seconds\n"); return 2 };
            seconds = s;
        } else if let Some(v) = opt_value(a, b"--timeout") {
            let Some(t) = parse_u32(v) else { puts(out, "netspeed: invalid --timeout\n"); return 2 };
            timeout = t;
        } else if a == b"--timeout" {
            i += 1;
            if i >= args.len() { puts(out, "netspeed: missing --timeout value\n"); return 2; }
            let Some(t) = parse_u32(args[i]) else { puts(out, "netspeed: invalid --timeout\n"); return 2 };
            timeout = t;
        } else if a.starts_with(b"-") {
            puts(out, "netspeed: unknown option for lan\n");
            return 2;
        } else if positional == 0 && host.is_none() {
            host = Some(a);
            positional += 1;
        } else {
            puts(out, "netspeed: unexpected argument\n");
            return 2;
        }
        i += 1;
    }
    let Some(host) = host else {
        puts(out, "netspeed: lan requires --host HOST (LAN/NAS HTTP peer)\n");
        return 2;
    };
    if !valid_host(host) {
        puts(out, "netspeed: invalid host (1-63 letters, digits, '.', '-', '_')\n");
        return 2;
    }
    if port == 0 || port > 65535 {
        puts(out, "netspeed: port must be 1-65535\n");
        return 2;
    }
    if seconds == 0 || seconds > 30 {
        puts(out, "netspeed: seconds must be 1-30\n");
        return 2;
    }
    if timeout < 100 || timeout > 30000 {
        puts(out, "netspeed: timeout must be 100-30000 ms\n");
        return 2;
    }
    if !valid_path(path) {
        puts(out, "netspeed: invalid path (1-96 printable, non-space chars)\n");
        return 2;
    }
    let mut req = [0u8; 512];
    let (req_len, _) = netspeed::build_http_request(host, path, upload, &mut req);
    if req_len == 0 {
        puts(out, "netspeed: request exceeds transport limit (shorten host/path)\n");
        return 2;
    }
    let stamp = stamp_now();
    let mut io = SysNetIo;
    let rec = netspeed::run_lan(&mut io, host, port as u16, path, seconds, timeout,
                                upload, &stamp);
    print_summary(out, &rec);
    save_and_report(out, &rec);
    if rec.bytes == 0 || rec.requests == 0 {
        puts(out, "netspeed: no payload measured (peer unreachable or not HTTP)\n");
        1
    } else {
        0
    }
}

fn cmd_history(out: &mut dyn Sink, args: &[&[u8]]) -> i32 {
    if want_help(args) {
        super::cmds::help_print_topic(b"netspeed", out);
        return 0;
    }
    let mut limit = 20u32;
    if args.len() > 1 {
        puts(out, "netspeed: history takes at most one LIMIT argument\n");
        return 2;
    }
    if args.len() == 1 {
        let Some(n) = parse_u32(args[0]) else { puts(out, "netspeed: invalid history limit\n"); return 2 };
        if n == 0 || n as usize > netspeed::HISTORY_KEEP_MAX {
            puts(out, "netspeed: history limit must be 1-32\n");
            return 2;
        }
        limit = n;
    }
    let mut buf = [0u8; netspeed::HISTORY_FILE_MAX];
    let n = netspeed_fs::load_history(&mut buf);
    if n == 0 {
        puts(out, "netspeed: no saved records\n");
        return 0;
    }
    let mut ranges = [(0usize, 0usize); netspeed::HISTORY_KEEP_MAX];
    let mut count = 0usize;
    let mut i = 0usize;
    while i < n {
        let start = i;
        while i < n && buf[i] != b'\n' {
            i += 1;
        }
        let mut end = i;
        if end > start && buf[end - 1] == b'\r' {
            end -= 1;
        }
        if i < n {
            i += 1;
        }
        if end <= start {
            continue;
        }
        if netspeed::parse_history_line(&buf[start..end]).is_none() {
            continue;
        }
        if count < ranges.len() {
            ranges[count] = (start, end);
            count += 1;
        } else {
            for k in 1..ranges.len() {
                ranges[k - 1] = ranges[k];
            }
            ranges[ranges.len() - 1] = (start, end);
        }
    }
    if count == 0 {
        puts(out, "netspeed: no valid saved records\n");
        return 0;
    }
    puts(out, "netspeed: saved speed-test records (newest first):\n");
    let show = (limit as usize).min(count);
    let mut view = [0u8; 512];
    for k in 0..show {
        let (s, e) = ranges[count - 1 - k];
        let Some(rec) = netspeed::parse_history_line(&buf[s..e]) else { continue };
        let vn = netspeed::format_history_view(&rec, &mut view);
        if vn > 0 {
            out.write(&view[..vn]);
            puts(out, "\n");
        }
    }
    0
}

fn cmd_clear(out: &mut dyn Sink, args: &[&[u8]]) -> i32 {
    if want_help(args) {
        super::cmds::help_print_topic(b"netspeed", out);
        return 0;
    }
    if !args.is_empty() {
        puts(out, "netspeed: clear takes no arguments\n");
        return 2;
    }
    if !netspeed_fs::history_exists() {
        puts(out, "netspeed: no saved records\n");
        return 0;
    }
    if netspeed_fs::clear_history() {
        puts(out, "netspeed: history cleared\n");
        0
    } else {
        puts(out, "netspeed: failed to clear history\n");
        1
    }
}

pub fn cmd_netspeed(shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
    let _ = shell;
    if cmd.argc < 2 {
        usage(out);
        return 2;
    }
    let sub = cmd.argv[1];
    let rest = &cmd.argv[2..cmd.argc];
    if sub == b"--help" || sub == b"-h" || sub == b"help" {
        super::cmds::help_print_topic(b"netspeed", out);
        return 0;
    }
    if sub == b"--version" || sub == b"-V" || sub == b"version" {
        puts(out, "netspeed 1.0\n");
        return 0;
    }
    match sub {
        b"ping" | b"latency" | b"loss" => cmd_ping(out, rest),
        b"lan" | b"bandwidth" | b"speed" => cmd_lan(out, rest),
        b"history" | b"hist" => cmd_history(out, rest),
        b"clear" => cmd_clear(out, rest),
        _ => {
            puts(out, "netspeed: unknown command '");
            out.write(sub);
            puts(out, "'\n");
            usage(out);
            2
        }
    }
}
