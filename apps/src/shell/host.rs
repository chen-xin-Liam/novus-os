//! Host and NIS domain name utilities: `hostname`, `domainname`,
//! `dnsdomainname`, `nisdomainname` and `ypdomainname`.
//!
//! Novus OS nsh has one static host identity, matching `uname -n` and the
//! session user exposed by `whoami`/`id`: node name "novus", no DNS domain,
//! no aliases, loopback address 127.0.0.1 and no NIS domain. These commands
//! expose those facts with the option scanning, last-display-option-wins
//! behavior, help text, diagnostics and exit statuses of GNU hostname 3.23.
//! Changing the host name or NIS domain name is refused explicitly because
//! the kernel has no set-hostname interface and `uname -n` is static.

use super::{Cmd, Sink, Shell, Stdin};

const HOST_HELP: &str = "Usage: hostname [-b] {hostname|-F file}         set host name (from file)
       hostname [-a|-A|-d|-f|-i|-I|-s|-y]       display formatted name
       hostname                                 display host name

       {yp,nis,}domainname {nisdomain|-F file}  set NIS domain name (from file)
       {yp,nis,}domainname                      display NIS domain name

       dnsdomainname                            display dns domain name

       hostname -V|--version|-h|--help          print info and exit

Program name:
       {yp,nis,}domainname=hostname -y
       dnsdomainname=hostname -d

Program options:
    -a, --alias            alias names
    -A, --all-fqdns        all long host names (FQDNs)
    -b, --boot             set default hostname if none available
    -d, --domain           DNS domain name
    -f, --fqdn, --long     long host name (FQDN)
    -F, --file             read host name or NIS domain name from given file
    -i, --ip-address       addresses for the host name
    -I, --all-ip-addresses all addresses for the host
    -s, --short            short host name
    -y, --yp, --nis        NIS/YP domain name

Description:
   This command can get or set the host name or the NIS domain name. You can
   also get the DNS domain or the FQDN (fully qualified domain name).
   Unless you are using bind or NIS for host lookups you can change the
   FQDN (Fully Qualified Domain Name) and the DNS domain name (which is
   part of the FQDN) in the /etc/hosts file.
";

const VERSION: &str = "hostname (Novus OS nsh) 1.0\n";
const NODE_NAME: &[u8] = b"novus";

#[derive(Clone, Copy, PartialEq)]
enum Applet {
    Hostname,
    Domainname,
    DnsDomainname,
    NisDomainname,
    YpDomainname,
}

impl Applet {
    fn prog(self) -> &'static str {
        match self {
            Applet::Hostname => "hostname",
            Applet::Domainname => "domainname",
            Applet::DnsDomainname => "dnsdomainname",
            Applet::NisDomainname => "nisdomainname",
            Applet::YpDomainname => "ypdomainname",
        }
    }

    fn is_domain_setter(self) -> bool {
        matches!(
            self,
            Applet::Domainname | Applet::NisDomainname | Applet::YpDomainname
        )
    }
}

#[derive(Clone, Copy, PartialEq)]
enum Mode {
    Default,
    Node,
    Short,
    Fqdn,
    Domain,
    Alias,
    AllFqdn,
    Ip,
    AllIp,
    Nis,
}

struct LongOpt {
    name: &'static [u8],
    mode: Mode,
    special: u8, // 0 normal display, 1 help, 2 version, 3 boot, 4 file
}

// Order matters for getopt_long's ambiguous-prefix list (GNU hostname prints
// all-fqdns before alias and all-ip-addresses, and file before fqdn).
const LONG_OPTS: [LongOpt; 14] = [
    LongOpt { name: b"all-fqdns", mode: Mode::AllFqdn, special: 0 },
    LongOpt { name: b"alias", mode: Mode::Alias, special: 0 },
    LongOpt { name: b"all-ip-addresses", mode: Mode::AllIp, special: 0 },
    LongOpt { name: b"boot", mode: Mode::Default, special: 3 },
    LongOpt { name: b"domain", mode: Mode::Domain, special: 0 },
    LongOpt { name: b"file", mode: Mode::Default, special: 4 },
    LongOpt { name: b"fqdn", mode: Mode::Fqdn, special: 0 },
    LongOpt { name: b"long", mode: Mode::Fqdn, special: 0 },
    LongOpt { name: b"ip-address", mode: Mode::Ip, special: 0 },
    LongOpt { name: b"short", mode: Mode::Short, special: 0 },
    LongOpt { name: b"yp", mode: Mode::Nis, special: 0 },
    LongOpt { name: b"nis", mode: Mode::Nis, special: 0 },
    LongOpt { name: b"help", mode: Mode::Default, special: 1 },
    LongOpt { name: b"version", mode: Mode::Default, special: 2 },
];

fn puts(out: &mut dyn Sink, s: &str) {
    out.write(s.as_bytes());
}

fn putb(out: &mut dyn Sink, b: &[u8]) {
    out.write(b);
}

fn oneline(out: &mut dyn Sink, b: &[u8]) {
    putb(out, b);
    out.write(b"\n");
}

fn usage(out: &mut dyn Sink) -> i32 {
    puts(out, HOST_HELP);
    255
}

fn invalid_short(out: &mut dyn Sink, prog: &str, ch: u8) -> i32 {
    puts(out, prog);
    puts(out, ": invalid option -- '");
    out.write(&[ch]);
    puts(out, "'\n");
    usage(out)
}

fn long_matches(name: &[u8], key: &[u8]) -> bool {
    name.len() >= key.len() && &name[..key.len()] == key
}

pub(super) fn cmd_hostname(
    _shell: &mut Shell,
    cmd: &Cmd,
    _stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    run(Applet::Hostname, cmd, out)
}

pub(super) fn cmd_domainname(
    _shell: &mut Shell,
    cmd: &Cmd,
    _stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    run(Applet::Domainname, cmd, out)
}

pub(super) fn cmd_dnsdomainname(
    _shell: &mut Shell,
    cmd: &Cmd,
    _stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    run(Applet::DnsDomainname, cmd, out)
}

pub(super) fn cmd_nisdomainname(
    _shell: &mut Shell,
    cmd: &Cmd,
    _stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    run(Applet::NisDomainname, cmd, out)
}

pub(super) fn cmd_ypdomainname(
    _shell: &mut Shell,
    cmd: &Cmd,
    _stdin: &mut Stdin,
    out: &mut dyn Sink,
) -> i32 {
    run(Applet::YpDomainname, cmd, out)
}

fn run(applet: Applet, cmd: &Cmd, out: &mut dyn Sink) -> i32 {
    let prog = applet.prog();
    let mut mode = Mode::Default;
    let mut have_file = false;
    let mut nops = 0usize;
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
            let mut count = 0usize;
            let mut only = 0usize;
            let mut i = 0usize;
            while i < LONG_OPTS.len() {
                if long_matches(LONG_OPTS[i].name, key) {
                    count += 1;
                    only = i;
                }
                i += 1;
            }
            if count == 0 {
                puts(out, prog);
                puts(out, ": unrecognized option '");
                putb(out, a);
                puts(out, "'\n");
                return usage(out);
            }
            if count > 1 {
                puts(out, prog);
                puts(out, ": option '--");
                putb(out, key);
                puts(out, "' is ambiguous; possibilities:");
                let mut j = 0usize;
                while j < LONG_OPTS.len() {
                    if long_matches(LONG_OPTS[j].name, key) {
                        puts(out, " '--");
                        putb(out, LONG_OPTS[j].name);
                        puts(out, "'");
                    }
                    j += 1;
                }
                puts(out, "\n");
                return usage(out);
            }
            let opt = &LONG_OPTS[only];
            if eq.is_some() && opt.special != 4 {
                puts(out, prog);
                puts(out, ": option '--");
                putb(out, opt.name);
                puts(out, "' doesn't allow an argument\n");
                return usage(out);
            }
            match opt.special {
                1 => return usage(out),
                2 => {
                    puts(out, VERSION);
                    return 0;
                }
                3 => {}
                4 => {
                    if eq.is_some() {
                        have_file = true;
                    } else if k + 1 < cmd.argc {
                        k += 1;
                        have_file = true;
                    } else {
                        puts(out, prog);
                        puts(out, ": option '--file' requires an argument\n");
                        return usage(out);
                    }
                }
                _ => mode = opt.mode,
            }
            k += 1;
            continue;
        }
        if !opts_done && a.len() > 1 && a[0] == b'-' {
            let mut p = 1usize;
            while p < a.len() {
                let ch = a[p];
                match ch {
                    b'a' => mode = Mode::Alias,
                    b'A' => mode = Mode::AllFqdn,
                    b'b' => {}
                    b'd' => mode = Mode::Domain,
                    b'f' => mode = Mode::Fqdn,
                    b'i' => mode = Mode::Ip,
                    b'I' => mode = Mode::AllIp,
                    b's' => mode = Mode::Short,
                    b'y' => mode = Mode::Nis,
                    b'h' => return usage(out),
                    b'V' => {
                        puts(out, VERSION);
                        return 0;
                    }
                    b'F' => {
                        if p + 1 < a.len() {
                            have_file = true;
                            break;
                        } else if k + 1 < cmd.argc {
                            k += 1;
                            have_file = true;
                            break;
                        } else {
                            puts(out, prog);
                            puts(out, ": option requires an argument -- 'F'\n");
                            return usage(out);
                        }
                    }
                    _ => return invalid_short(out, prog, ch),
                }
                p += 1;
            }
            k += 1;
            continue;
        }
        nops += 1;
        k += 1;
    }

    if nops > 1 {
        return usage(out);
    }
    if nops == 1 {
        if mode != Mode::Default || applet == Applet::DnsDomainname {
            return usage(out);
        }
        if applet.is_domain_setter() {
            puts(out, prog);
            puts(out, ": setting the NIS domain name is not supported by nsh ");
            puts(out, prog);
            puts(out, "\n");
        } else {
            puts(out, prog);
            puts(out, ": setting the host name is not supported by nsh ");
            puts(out, prog);
            puts(out, "\n");
        }
        return 1;
    }
    if have_file {
        if applet.is_domain_setter() {
            puts(out, prog);
            puts(out, ": setting the NIS domain name is not supported by nsh ");
            puts(out, prog);
            puts(out, "\n");
        } else {
            puts(out, prog);
            puts(out, ": setting the host name is not supported by nsh ");
            puts(out, prog);
            puts(out, "\n");
        }
        return 1;
    }
    if mode == Mode::Default {
        match applet {
            Applet::Hostname => mode = Mode::Node,
            Applet::Domainname => {
                puts(out, "(none)\n");
                return 0;
            }
            Applet::DnsDomainname => mode = Mode::Domain,
            Applet::NisDomainname | Applet::YpDomainname => mode = Mode::Nis,
        }
    }
    match mode {
        Mode::Node | Mode::Short | Mode::Fqdn => oneline(out, NODE_NAME),
        Mode::Domain => {}
        Mode::Alias => out.write(b"\n"),
        Mode::AllFqdn => oneline(out, NODE_NAME),
        Mode::Ip | Mode::AllIp => oneline(out, b"127.0.0.1"),
        Mode::Nis => {
            puts(out, prog);
            puts(out, ": Local domain name not set\n");
            return 1;
        }
        Mode::Default => {}
    }
    0
}