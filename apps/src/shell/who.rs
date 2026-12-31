//! `who`: report the single local nsh session.
//!
//! Novus nsh has one console session for `USER` (normally `user`) on the
//! built-in `/dev/console` terminal.  This builtin follows GNU coreutils
//! 8.32's option table, help text, diagnostics and output column widths.
//! A FILE operand behaves like an empty utmp file (no output, status 0);
//! GNU options for other utmp record types return an explicit unsupported
//! diagnostic rather than silently accepting them.

use super::{Cmd, Sink, Shell, Stdin};

const WHO_HELP: &str = r#"Usage: who [OPTION]... [ FILE | ARG1 ARG2 ]
Print information about users who are currently logged in.

  -a, --all         same as -b -d --login -p -r -t -T -u
  -b, --boot        time of last system boot
  -d, --dead        print dead processes
  -H, --heading     print line of column headings
      --ips         print ips instead of hostnames. with --lookup,
                    canonicalizes based on stored IP, if available,
                    rather than stored hostname
  -l, --login       print system login processes
      --lookup      attempt to canonicalize hostnames via DNS
  -m                only hostname and user associated with stdin
  -p, --process     print active processes spawned by init
  -q, --count       all login names and number of users logged on
  -r, --runlevel    print current runlevel
  -s, --short       print only name, line, and time (default)
  -t, --time        print last system clock change
  -T, -w, --mesg    add user's message status as +, - or ?
  -u, --users       list users logged in
      --message     same as -T
      --writable    same as -T
      --help     display this help and exit
      --version  output version information and exit

If FILE is not specified, use /var/run/utmp.  /var/log/wtmp as FILE is common.
If ARG1 ARG2 given, -m presumed: 'am i' or 'mom likes' are usual.

GNU coreutils online help: <https://www.gnu.org/software/coreutils/>
Report any translation bugs to <https://translationproject.org/team/>
Full documentation <https://www.gnu.org/software/coreutils/who>
or available locally via: info '(coreutils) who invocation'
"#;
const LONG_OPTS: [(&[u8], u8); 18] = [
    (b"all", 1),
    (b"boot", 2),
    (b"count", 3),
    (b"dead", 4),
    (b"heading", 5),
    (b"ips", 6),
    (b"login", 7),
    (b"lookup", 8),
    (b"message", 9),
    (b"mesg", 9),
    (b"process", 10),
    (b"runlevel", 11),
    (b"short", 12),
    (b"time", 13),
    (b"users", 14),
    (b"writable", 15),
    (b"help", 16),
    (b"version", 17),
];

fn puts(out: &mut dyn Sink, s: &str) {
    out.write(s.as_bytes());
}

fn putb(out: &mut dyn Sink, b: &[u8]) {
    out.write(b);
}

fn putc(out: &mut dyn Sink, c: u8) {
    out.write(&[c]);
}

fn put_2dig(out: &mut dyn Sink, v: u16) {
    if v < 10 {
        putc(out, b'0');
    }
    let tens = (v / 10) % 10;
    let ones = v % 10;
    putc(out, b'0' + tens as u8);
    putc(out, b'0' + ones as u8);
}

fn put_dec4(out: &mut dyn Sink, v: u16) {
    putc(out, b'0' + ((v / 1000) % 10) as u8);
    putc(out, b'0' + ((v / 100) % 10) as u8);
    putc(out, b'0' + ((v / 10) % 10) as u8);
    putc(out, b'0' + (v % 10) as u8);
}

fn print_time(out: &mut dyn Sink) {
    if let Some(now) = crate::sys::localtime() {
        put_dec4(out, now.year);
        putc(out, b'-');
        put_2dig(out, now.month as u16);
        putc(out, b'-');
        put_2dig(out, now.day as u16);
        putc(out, b' ');
        put_2dig(out, now.hour as u16);
        putc(out, b':');
        put_2dig(out, now.minute as u16);
    } else {
        puts(out, "1970-01-01 00:00");
    }
}

fn print_session(shell: &Shell, out: &mut dyn Sink) {
    let name: &[u8] = shell.get_var(b"USER").unwrap_or(b"user");
    putb(out, name);
    let mut pad = if name.len() < 8 { 8 - name.len() } else { 0 };
    while pad > 0 {
        putc(out, b' ');
        pad -= 1;
    }
    putc(out, b' ');
    puts(out, "/dev/console ");
    print_time(out);
    putc(out, b'\n');
}

fn print_count(shell: &Shell, out: &mut dyn Sink) {
    let name: &[u8] = shell.get_var(b"USER").unwrap_or(b"user");
    putb(out, name);
    puts(out, "\n# users=1\n");
}

fn short_unsupported(out: &mut dyn Sink, ch: u8) -> i32 {
    puts(out, "who: invalid option -- '");
    putc(out, ch);
    puts(out, "'\nTry 'who --help' for more information.\n");
    1
}

fn long_unsupported(out: &mut dyn Sink, name: &[u8]) -> i32 {
    puts(out, "who: option '--");
    putb(out, name);
    puts(out, "' is not supported in nsh\n");
    1
}

pub(super) fn cmd_who(
    shell: &mut Shell,
    cmd: &Cmd,
    _stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    let mut only_operands = false;
    let mut operands: [&[u8]; 2] = [b""; 2];
    let mut nops = 0usize;
    let mut many = 0usize;
    let mut heading = false;
    let mut count_users = false;
    let mut i = 1usize;
    while i < cmd.argc {
        let a = cmd.argv[i];
        if !only_operands && a == b"--" {
            only_operands = true;
            i += 1;
            continue;
        }
        if !only_operands && a.len() > 2 && a[0] == b'-' && a[1] == b'-' {
            let body = &a[2..];
            let eq_at = body.iter().position(|&c| c == b'=');
            let key: &[u8] = match eq_at { Some(q) => &body[..q], None => body };
            let mut exact: Option<usize> = None;
            let mut hit: Option<usize> = None;
            let mut nmatch = 0usize;
            let mut ti = 0usize;
            while ti < LONG_OPTS.len() {
                let name = LONG_OPTS[ti].0;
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
                puts(out, "who: unrecognized option '");
                putb(out, a);
                puts(out, "'\nTry 'who --help' for more information.\n");
                return 1;
            }
            if nmatch > 1 {
                puts(out, "who: option '");
                putb(out, a);
                puts(out, "' is ambiguous; possibilities:");
                let mut qi = 0usize;
                while qi < LONG_OPTS.len() {
                    if LONG_OPTS[qi].0.starts_with(key) {
                        puts(out, " '--");
                        putb(out, LONG_OPTS[qi].0);
                        puts(out, "'");
                    }
                    qi += 1;
                }
                puts(out, "\nTry 'who --help' for more information.\n");
                return 1;
            }
            let (name, id) = LONG_OPTS[exact.or(hit).unwrap()];
            if eq_at.is_some() {
                puts(out, "who: option '--");
                putb(out, name);
                puts(out, "' doesn't allow an argument\nTry 'who --help' for more information.\n");
                return 1;
            }
            match id {
                3 => count_users = true,
                5 => heading = true,
                12 => {}
                16 => {
                    puts(out, WHO_HELP);
                    return 0;
                }
                17 => {
                    puts(out, "who (Novus OS nsh) 1.0\n");
                    return 0;
                }
                _ => return long_unsupported(out, name),
            }
            i += 1;
            continue;
        }
        if !only_operands && a.len() > 1 && a[0] == b'-' && a != b"-" {
            let mut j = 1usize;
            while j < a.len() {
                match a[j] {
                    b'H' => heading = true,
                    b'q' => count_users = true,
                    b's' => {}
                    b'm' => {}
                    ch => return short_unsupported(out, ch),
                }
                j += 1;
            }
            i += 1;
            continue;
        }
        if nops < operands.len() {
            operands[nops] = a;
            nops += 1;
        } else if many == 0 {
            many = i;
        }
        i += 1;
    }
    if many != 0 {
        puts(out, "who: extra operand '");
        putb(out, cmd.argv[many]);
        puts(out, "'\nTry 'who --help' for more information.\n");
        return 1;
    }
    if nops == 1 {
        /* FILE operand: Novus has no utmp parser, so a file yields no
         * records just like an empty utmp file. */
        return 0;
    }
    if count_users {
        print_count(shell, out);
        return 0;
    }
    if heading {
        puts(out, "NAME     LINE         TIME         COMMENT\n");
    }
    print_session(shell, out);
    0
}
