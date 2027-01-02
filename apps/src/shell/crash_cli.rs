//! `crash` command (nsh): inspect crash records captured by the kernel,
//! show the latest crash log written to /Novus/logs/crash/latest.log.

use super::{Cmd, Sink, Shell, Stdin};
use crate::crashfmt;
use crate::fs;

const LOG_PATH: &str = "/Novus/logs/crash/latest.log";

fn puts(out: &mut dyn Sink, s: &str) {
    out.write(s.as_bytes());
}

struct Line {
    b: [u8; 384],
    n: usize,
}

impl Line {
    fn new() -> Line {
        Line { b: [0; 384], n: 0 }
    }
    fn s(&mut self, s: &str) -> &mut Line {
        let _ = crashfmt::push_str(&mut self.b, &mut self.n, s);
        self
    }
    fn u(&mut self, v: u64) -> &mut Line {
        let _ = crashfmt::push_u64(&mut self.b, &mut self.n, v);
        self
    }
    fn h(&mut self, v: u64) -> &mut Line {
        let _ = crashfmt::push_hex64(&mut self.b, &mut self.n, v);
        self
    }
    fn bytes(&self) -> &[u8] {
        &self.b[..self.n]
    }
    fn flush(&self, out: &mut dyn Sink) {
        out.write(self.bytes());
    }
}

fn usage(out: &mut dyn Sink) {
    puts(out,
        "Usage: crash [COMMAND]\n\
         Inspect crash records captured by the kernel and the latest crash log.\n\
           crash | crash info     show the newest crash record and counters\n\
           crash list             list retained crash records (newest first)\n\
           crash log              print /Novus/logs/crash/latest.log\n\
           crash --help | --version\n\
         Fatal user exceptions and uncaught SIGQUIT/SIGILL/SIGTRAP/SIGABRT/\n\
         SIGBUS/SIGFPE/SIGSEGV are captured with registers and written to\n\
         /Novus/logs/crash/crash-NNNNNN.log (newest 8 kept, plus latest.log).\n");
}

fn print_info(out: &mut dyn Sink) -> i32 {
    let Some(st) = crate::sys::crash_stats() else {
        puts(out, "crash: error: crash service unavailable\n");
        return 1;
    };
    let Some(rec) = crate::sys::crash_last() else {
        puts(out, "crash: no crash records\n");
        return 1;
    };
    let mut l = Line::new();
    l.s("crash: #").u(rec.seq)
        .s(" ").s(rec.name_str())
        .s(" kind=").s(rec.kind_name())
        .s(" signal=").s(crashfmt::signal_name(rec.signal))
        .s("(").u(rec.signal as u64).s(")")
        .s(" pid=").u(rec.pid)
        .s(" tid=").u(rec.tid)
        .s(" vector=").u(rec.vector as u64)
        .s(" err=").h(rec.errcode)
        .s(" cr2=").h(rec.cr2)
        .s(" rip=").h(rec.rip)
        .s("\n");
    l.flush(out);
    let mut l = Line::new();
    l.s("crash: log=").s(rec.log_path_str())
        .s(" state=").s(rec.log_state_name())
        .s(" bytes=").u(rec.log_bytes as u64)
        .s("\n");
    l.flush(out);
    let mut l = Line::new();
    l.s("crash: total=").u(st.count as u64)
        .s(" retained=").u(st.ring_count as u64)
        .s(" written=").u(st.log_ok_count as u64)
        .s(" dropped=").u(st.dropped)
        .s("\n");
    l.flush(out);
    0
}

fn print_list(out: &mut dyn Sink) -> i32 {
    let Some(st) = crate::sys::crash_stats() else {
        puts(out, "crash: error: crash service unavailable\n");
        return 1;
    };
    if st.count == 0 || st.ring_count == 0 {
        puts(out, "crash: no crash records\n");
        return 1;
    }
    let mut shown = 0u32;
    let mut i = 0u32;
    while i < st.ring_count && i < crashfmt::CRASH_RING_MAX {
        let Some(rec) = crate::sys::crash_get(i) else {
            break;
        };
        let mut l = Line::new();
        l.s("crash: #").u(rec.seq)
            .s(" ").s(crashfmt::signal_name(rec.signal))
            .s(" ").s(rec.name_str())
            .s(" pid=").u(rec.pid)
            .s(" log=").s(rec.log_path_str())
            .s(" [").s(rec.log_state_name()).s("]\n");
        l.flush(out);
        shown += 1;
        i += 1;
    }
    let mut l = Line::new();
    l.s("crash: ").u(shown as u64)
        .s(" shown of ").u(st.ring_count as u64)
        .s(" retained (").u(st.count as u64).s(" total)\n");
    l.flush(out);
    0
}

fn print_log(out: &mut dyn Sink) -> i32 {
    let Some(fd) = fs::open(LOG_PATH, false) else {
        puts(out, "crash: error: no crash log at ");
        puts(out, LOG_PATH);
        puts(out, "\n");
        return 1;
    };
    let mut buf = [0u8; 512];
    let mut rc = 0;
    loop {
        let n = fs::read(fd, &mut buf);
        if n < 0 {
            puts(out, "crash: error: cannot read crash log\n");
            rc = 1;
            break;
        }
        if n == 0 {
            break;
        }
        out.write(&buf[..n as usize]);
    }
    let _ = fs::close(fd);
    rc
}

pub fn cmd_crash(_shell: &mut Shell, cmd: &Cmd, _stdin: &mut Stdin,
                 out: &mut dyn Sink) -> i32 {
    if cmd.argc >= 2 {
        let sub = cmd.argv[1];
        if sub == b"--help" || sub == b"-h" || sub == b"help" {
            usage(out);
            return 0;
        }
        if sub == b"--version" || sub == b"-V" {
            puts(out, "crash (Novus OS nsh) 1.0\n");
            return 0;
        }
        if sub == b"info" {
            if cmd.argc != 2 {
                puts(out, "crash: usage: crash info\n");
                return 2;
            }
            return print_info(out);
        }
        if sub == b"list" {
            if cmd.argc != 2 {
                puts(out, "crash: usage: crash list\n");
                return 2;
            }
            return print_list(out);
        }
        if sub == b"log" {
            if cmd.argc != 2 {
                puts(out, "crash: usage: crash log\n");
                return 2;
            }
            return print_log(out);
        }
        puts(out, "crash: unknown command '");
        out.write(sub);
        puts(out, "'\n");
        usage(out);
        return 2;
    }
    print_info(out)
}
