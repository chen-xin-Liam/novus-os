//! Host-side regression test for the pure network speed-test engine
//! (`apps/src/netspeed.rs`): latency/loss statistics, LAN HTTP throughput,
//! HTTP helpers, history TSV serialisation/compaction and formatting.
//!
//! Run via scripts/netspeed-selftest.sh (no kernel or real network needed).

#[path = "../apps/src/netspeed.rs"]
mod netspeed;

use netspeed::*;

struct Runner {
    checks: u32,
    fails: u32,
}

impl Runner {
    fn new() -> Runner { Runner { checks: 0, fails: 0 } }
    fn ok(&mut self, name: &str, cond: bool) {
        self.checks += 1;
        if !cond {
            self.fails += 1;
            println!("  FAIL {}", name);
        }
    }
    fn eq<T: PartialEq + core::fmt::Debug>(&mut self, name: &str, got: T, want: T) {
        self.checks += 1;
        if got != want {
            self.fails += 1;
            println!("  FAIL {}: got {:?}, want {:?}", name, got, want);
        }
    }
}

struct FakeIo {
    now: u64,
    udp_calls: u32,
    tcp_calls: u32,
    udp_latency_us: u64,
    tcp_latency_us: u64,
    udp_result: i64,
    drop_udp: Vec<u32>,
    tcp_reply_body: usize,
    tcp_fail: bool,
    last_udp_tx: Vec<u8>,
    last_tcp_tx: Vec<u8>,
    sleeps_ms: u64,
}

impl FakeIo {
    fn new() -> FakeIo {
        FakeIo {
            now: 0,
            udp_calls: 0,
            tcp_calls: 0,
            udp_latency_us: 12_000,
            tcp_latency_us: 100_000,
            udp_result: 29,
            drop_udp: Vec::new(),
            tcp_reply_body: 1000,
            tcp_fail: false,
            last_udp_tx: Vec::new(),
            last_tcp_tx: Vec::new(),
            sleeps_ms: 0,
        }
    }
}

impl NetIo for FakeIo {
    fn now_us(&mut self) -> u64 { self.now }
    fn sleep_ms(&mut self, ms: u32) {
        self.sleeps_ms += ms as u64;
        self.now += ms as u64 * 1000;
    }
    fn probe_udp(&mut self, _host: &[u8], port: u16, tx: &[u8], timeout_ms: u32,
                 rx: &mut [u8]) -> i64 {
        self.udp_calls += 1;
        self.last_udp_tx = tx.to_vec();
        if self.drop_udp.contains(&self.udp_calls) {
            self.now += timeout_ms as u64 * 1000;
            return -3;
        }
        self.now += self.udp_latency_us;
        let resp = if port == 53 { &DNS_PROBE[..] } else { b"NOVUS-ACK\n" };
        let n = resp.len().min(rx.len());
        rx[..n].copy_from_slice(&resp[..n]);
        if self.udp_result >= 0 { n as i64 } else { self.udp_result }
    }
    fn probe_tcp(&mut self, _host: &[u8], _port: u16, tx: &[u8], _timeout_ms: u32,
                 rx: &mut [u8]) -> i64 {
        self.tcp_calls += 1;
        self.last_tcp_tx = tx.to_vec();
        if self.tcp_fail {
            self.now += 20_000;
            return -3;
        }
        self.now += self.tcp_latency_us;
        let mut resp = Vec::new();
        if tx.starts_with(b"HEAD ") {
            resp.extend_from_slice(b"HTTP/1.0 200 OK\r\nContent-Length: 10\r\n\r\n");
        } else if tx.starts_with(b"POST ") {
            resp.extend_from_slice(b"HTTP/1.0 200 OK\r\nContent-Length: 2\r\n\r\nOK");
        } else {
            resp.extend_from_slice(b"HTTP/1.0 200 OK\r\nContent-Length: 1000\r\n\r\n");
            resp.resize(resp.len() + self.tcp_reply_body, b'x');
        }
        let n = resp.len().min(rx.len());
        rx[..n].copy_from_slice(&resp[..n]);
        n as i64
    }
}

const STAMP: &[u8] = b"2027-01-02 20:00:00";

fn main() {
    let mut r = Runner::new();

    // ---- timestamp / basic helpers ----------------------------------------
    let ts = format_timestamp(2027, 1, 2, 9, 5, 7);
    r.eq("timestamp", &ts, b"2027-01-02 09:05:07");
    let mut buf = [0u8; 64];
    let mut p = 0usize;
    r.ok("put_u64 zero", put_u64(&mut buf, &mut p, 0) && &buf[..p] == b"0");
    p = 0;
    r.ok("put_u64 max", put_u64(&mut buf, &mut p, u64::MAX)
        && &buf[..p] == b"18446744073709551615");
    p = 0;
    r.ok("put_fixed 2dp pad", put_fixed(&mut buf, &mut p, 4, 2) && &buf[..p] == b"0.04");
    p = 0;
    r.ok("put_fixed 1dp", put_fixed(&mut buf, &mut p, 125, 1) && &buf[..p] == b"12.5");

    // ---- latency: DNS + loss stats ----------------------------------------
    let mut io = FakeIo::new();
    let rec = run_latency(&mut io, b"223.5.5.5", 53, 4, 1000, false, STAMP);
    r.eq("lat kind", rec.kind, KIND_LATENCY);
    r.eq("lat proto", rec.proto, PROTO_UDP);
    r.eq("lat target", rec.target_str(), "223.5.5.5");
    r.eq("lat when", rec.when_str(), "2027-01-02 20:00:00");
    r.eq("lat port", rec.port, 53);
    r.eq("lat sent", rec.sent, 4);
    r.eq("lat received", rec.received, 4);
    r.eq("lat lost", rec.lost, 0);
    r.eq("lat failures", rec.failures, 0);
    r.eq("lat requests", rec.requests, 4);
    r.eq("lat min", rec.min_us, 12_000);
    r.eq("lat avg", rec.avg_us, 12_000);
    r.eq("lat max", rec.max_us, 12_000);
    r.eq("lat jitter", rec.jitter_us, 0);
    r.eq("lat dns query sent", io.last_udp_tx, DNS_PROBE.to_vec());
    r.eq("lat sleeps 3*100ms", io.sleeps_ms, 300);
    r.eq("lat elapsed 3*100ms+4*12ms", rec.elapsed_ms, 348);
    r.eq("lat loss tenths", loss_tenths_percent(&rec), 0);
    let mut s = [0u8; 512];
    let n = format_latency_summary(&rec, &mut s);
    r.eq("lat summary",
         core::str::from_utf8(&s[..n]).unwrap(),
         "target=223.5.5.5:53 proto=udp sent=4 received=4 loss=0.0% min=12.00ms avg=12.00ms max=12.00ms jitter=0.00ms");

    // varying latency and one dropped probe
    let mut io = FakeIo::new();
    io.udp_latency_us = 10_000;
    io.drop_udp = vec![2];
    let rec = run_latency(&mut io, b"1.1.1.1", 53, 4, 500, false, STAMP);
    r.eq("loss1 sent", rec.sent, 4);
    r.eq("loss1 received", rec.received, 3);
    r.eq("loss1 lost", rec.lost, 1);
    r.eq("loss1 failures", rec.failures, 1);
    r.eq("loss1 min", rec.min_us, 10_000);
    r.eq("loss1 avg", rec.avg_us, 10_000);
    r.eq("loss1 max", rec.max_us, 10_000);
    r.eq("loss1 tenths", loss_tenths_percent(&rec), 250);
    let n = format_latency_summary(&rec, &mut s);
    r.ok("loss1 summary contains 25.0%",
         core::str::from_utf8(&s[..n]).unwrap().contains("loss=25.0%"));

    // jitter: latencies 5ms, 15ms, 10ms -> diffs 10,5 -> avg 7.5ms = 7500us
    let mut io = FakeIo::new();
    io.drop_udp = vec![];
    let mut seq = [5_000u64, 15_000, 10_000];
    // use a dedicated scripted IO via small wrapper
    struct SeqIo { now: u64, i: usize, seq: [u64; 3] }
    impl NetIo for SeqIo {
        fn now_us(&mut self) -> u64 { self.now }
        fn sleep_ms(&mut self, _ms: u32) {}
        fn probe_udp(&mut self, _h: &[u8], _p: u16, _tx: &[u8], _t: u32, _rx: &mut [u8]) -> i64 {
            self.now += self.seq[self.i.min(2)];
            self.i += 1;
            29
        }
        fn probe_tcp(&mut self, _h: &[u8], _p: u16, _tx: &[u8], _t: u32, _rx: &mut [u8]) -> i64 { -1 }
    }
    let mut sio = SeqIo { now: 0, i: 0, seq };
    let _ = &mut seq;
    let rec = run_latency(&mut sio, b"8.8.8.8", 53, 3, 1000, false, STAMP);
    r.eq("jitter min", rec.min_us, 5_000);
    r.eq("jitter max", rec.max_us, 15_000);
    r.eq("jitter avg", rec.avg_us, 10_000);
    r.eq("jitter avg abs diff", rec.jitter_us, 7_500);

    // generic UDP port (not DNS) sends text probe
    let mut io = FakeIo::new();
    let rec = run_latency(&mut io, b"192.168.1.1", 1234, 2, 300, false, STAMP);
    r.eq("udp generic recv", rec.received, 2);
    r.eq("udp generic tx", &io.last_udp_tx[..], b"NOVUS-NETSPEED\n");
    // TCP HEAD probe
    let mut io = FakeIo::new();
    let rec = run_latency(&mut io, b"example.com", 80, 2, 300, true, STAMP);
    r.eq("tcp proto", rec.proto, PROTO_TCP);
    r.eq("tcp recv", rec.received, 2);
    r.ok("tcp tx HEAD", io.last_tcp_tx.starts_with(b"HEAD / HTTP/1.0\r\nHost: example.com\r\n"));
    r.eq("tcp latency", rec.avg_us, 100_000);
    // all lost and defaults/clamps
    let mut io = FakeIo::new();
    io.drop_udp = vec![1, 2, 3, 4];
    let rec = run_latency(&mut io, b"192.0.2.1", 53, 0, 10, false, STAMP);
    r.eq("default count", rec.sent, 4);
    r.eq("all lost", rec.received, 0);
    r.eq("all lost avg", rec.avg_us, 0);
    r.eq("all lost min", rec.min_us, 0);
    r.eq("all lost max", rec.max_us, 0);
    r.eq("all lost tenths", loss_tenths_percent(&rec), 1000);
    // timeout clamp 100ms -> each lost probe advances 100ms
    r.eq("timeout clamp 100ms", io.now, 4 * 100_000 + 3 * 100_000);
    // count clamp 20
    let mut io = FakeIo::new();
    let rec = run_latency(&mut io, b"h", 53, 99, 1000, false, STAMP);
    r.eq("count clamp 20", rec.sent, 20);
    let n = format_latency_summary(&rec, &mut s);
    r.ok("loss summary contains 0.0%", core::str::from_utf8(&s[..n]).unwrap().contains("loss=0.0%"));

    // ---- HTTP helpers ------------------------------------------------------
    let mut req = [0u8; 512];
    let (rlen, blen) = build_http_request(b"192.168.1.10", b"/", false, &mut req);
    r.ok("GET request", rlen > 0 && blen == 0 && req[..4] == *b"GET ");
    r.ok("GET path", core::str::from_utf8(&req[..rlen]).unwrap()
        .starts_with("GET / HTTP/1.0\r\nHost: 192.168.1.10\r\n"));
    let (rlen2, blen2) = build_http_request(b"192.168.1.10", b"boot.img", false, &mut req);
    r.ok("GET normalises slash", rlen2 > 0 && blen2 == 0
        && core::str::from_utf8(&req[..rlen2]).unwrap().starts_with("GET /boot.img HTTP/1.0\r\n"));
    let (rlen3, blen3) = build_http_request(b"192.168.1.10", b"/upload", true, &mut req);
    r.ok("POST request", rlen3 > 0 && blen3 == 256 && rlen3 <= 512
        && core::str::from_utf8(&req[..rlen3]).unwrap().starts_with("POST /upload HTTP/1.0\r\n"));
    r.ok("POST body N", req[rlen3 - 256..rlen3].iter().all(|&b| b == b'N'));
    let (rlen4, _) = build_http_request(b"host", b"/", true, &mut req);
    r.ok("POST body_len", rlen4 > 0 && req[rlen4 - 1] == b'N');
    let longpath = [b'p'; 96];
    let (rlen5, _) = build_http_request(&[b'a'; 64], &longpath, true, &mut req);
    r.ok("too large request rejected", rlen5 == 0);
    r.eq("body after headers", http_body_len(b"HTTP/1.0 200 OK\r\n\r\nhello"), 5);
    r.eq("body empty", http_body_len(b"HTTP/1.0 200 OK\r\n\r\n"), 0);
    r.eq("body no separator", http_body_len(b"raw-bytes"), 9);

    // ---- LAN download throughput -----------------------------------------
    let mut io = FakeIo::new();
    io.tcp_latency_us = 200_000;
    io.tcp_reply_body = 1000;
    let rec = run_lan(&mut io, b"192.168.1.10", 80, b"/", 1, 5000, false, STAMP);
    r.eq("lan kind", rec.kind, KIND_LAN_DOWN);
    r.eq("lan proto", rec.proto, PROTO_HTTP);
    r.eq("lan requests", rec.requests, 5);
    r.eq("lan failures", rec.failures, 0);
    r.eq("lan bytes", rec.bytes, 5000);
    r.eq("lan elapsed ms", rec.elapsed_ms, 1000);
    r.eq("lan kib/s", kib_per_sec(&rec), 5);
    r.eq("lan mbps x100", mbps_x100(&rec), 4);
    let n = format_lan_summary(&rec, &mut s);
    r.eq("lan summary",
         core::str::from_utf8(&s[..n]).unwrap(),
         "target=192.168.1.10:80 direction=down bytes=5000 elapsed=1.00s rate=5KB/s 0.04Mbps requests=5 failures=0");
    r.ok("lan GET sent", io.last_tcp_tx.starts_with(b"GET / HTTP/1.0"));

    // upload counts POST body bytes (256 each)
    let mut io = FakeIo::new();
    io.tcp_latency_us = 200_000;
    let rec = run_lan(&mut io, b"192.168.1.10", 80, b"/up", 1, 5000, true, STAMP);
    r.eq("upload kind", rec.kind, KIND_LAN_UP);
    r.eq("upload bytes", rec.bytes, 5 * 256);
    r.eq("upload requests", rec.requests, 5);
    r.ok("upload POST sent", io.last_tcp_tx.starts_with(b"POST /up HTTP/1.0"));
    let n = format_lan_summary(&rec, &mut s);
    r.ok("upload summary direction up",
         core::str::from_utf8(&s[..n]).unwrap().contains("direction=up"));

    // failing LAN peer stops after 3 consecutive failures
    let mut io = FakeIo::new();
    io.tcp_fail = true;
    let rec = run_lan(&mut io, b"192.168.1.99", 80, b"/", 3, 500, false, STAMP);
    r.eq("lan fail requests", rec.requests, 0);
    r.eq("lan fail failures", rec.failures, 3);
    r.eq("lan fail bytes", rec.bytes, 0);
    r.eq("lan fail attempts", io.tcp_calls, 3);

    // max 512 request cap even with zero-latency fake and long duration
    struct FastIo { n: u32 }
    impl NetIo for FastIo {
        fn now_us(&mut self) -> u64 { 0 }
        fn sleep_ms(&mut self, _ms: u32) {}
        fn probe_tcp(&mut self, _h: &[u8], _p: u16, _tx: &[u8], _t: u32, _rx: &mut [u8]) -> i64 {
            self.n += 1;
            1
        }
        fn probe_udp(&mut self, _h: &[u8], _p: u16, _tx: &[u8], _t: u32, _rx: &mut [u8]) -> i64 { -1 }
    }
    let mut fast = FastIo { n: 0 };
    let rec = run_lan(&mut fast, b"h", 80, b"/", 30, 5000, false, STAMP);
    r.eq("lan max requests", rec.requests, MAX_REQUESTS);
    r.eq("lan max elapsed at least 1ms", rec.elapsed_ms, 1);

    // ---- history round-trip ------------------------------------------------
    let mut io = FakeIo::new();
    io.udp_latency_us = 15_000;
    io.drop_udp = vec![3];
    let lat = run_latency(&mut io, b"223.5.5.5", 53, 4, 1000, false, STAMP);
    let mut io = FakeIo::new();
    io.tcp_latency_us = 200_000;
    let lan = run_lan(&mut io, b"192.168.1.20", 8080, b"/speed.bin", 1, 3000, false, STAMP);
    let up = run_lan(&mut io, b"192.168.1.20", 8080, b"/up", 1, 3000, true, STAMP);

    let mut linebuf = [0u8; 512];
    let ln = format_history_line(&lat, &mut linebuf);
    r.ok("history line fits", ln > 0 && ln < 300);
    let parsed = parse_history_line(&linebuf[..ln]).expect("parse lat");
    r.eq("roundtrip kind", parsed.kind, lat.kind);
    r.eq("roundtrip proto", parsed.proto, lat.proto);
    r.eq("roundtrip when", parsed.when_str(), lat.when_str());
    r.eq("roundtrip target", parsed.target_str(), lat.target_str());
    r.eq("roundtrip port", parsed.port, lat.port);
    r.eq("roundtrip sent", parsed.sent, lat.sent);
    r.eq("roundtrip recv", parsed.received, lat.received);
    r.eq("roundtrip lost", parsed.lost, lat.lost);
    r.eq("roundtrip min", parsed.min_us, lat.min_us);
    r.eq("roundtrip avg", parsed.avg_us, lat.avg_us);
    r.eq("roundtrip max", parsed.max_us, lat.max_us);
    r.eq("roundtrip jitter", parsed.jitter_us, lat.jitter_us);
    r.eq("roundtrip bytes", parsed.bytes, lat.bytes);
    r.eq("roundtrip elapsed", parsed.elapsed_ms, lat.elapsed_ms);
    r.eq("roundtrip requests", parsed.requests, lat.requests);
    r.eq("roundtrip failures", parsed.failures, lat.failures);
    r.ok("roundtrip equality", parsed == lat);

    let mut lline = [0u8; 512];
    let lln = format_history_line(&lan, &mut lline);
    let pl = parse_history_line(&lline[..lln]).expect("parse lan");
    r.ok("lan roundtrip equality", pl == lan);
    let mut uline = [0u8; 512];
    let uln = format_history_line(&up, &mut uline);
    let pu = parse_history_line(&uline[..uln]).expect("parse up");
    r.ok("up roundtrip equality", pu == up);
    r.eq("lan kind name", lan.kind_name(), "lan-down");
    r.eq("up kind name", up.kind_name(), "lan-up");
    r.eq("lat kind name", lat.kind_name(), "latency");

    // CRLF and corruption rejection
    let mut crlf = linebuf[..ln].to_vec();
    crlf.extend_from_slice(b"\r");
    r.ok("parse CRLF", parse_history_line(&crlf).is_some());
    r.ok("reject empty", parse_history_line(b"").is_none());
    r.ok("reject bad version", parse_history_line(b"v2\tlatency\tudp\t2027-01-02 20:00:00\th\t53\t1\t1\t0\t0\t0\t0\t0\t0\t0\t1\t0").is_none());
    r.ok("reject extra field", parse_history_line(&lline[..lln].iter().copied().chain(*b"\textra").collect::<Vec<u8>>()).is_none());
    r.ok("reject truncated", parse_history_line(&lline[..lln - 2]).is_none());
    let mut bad = lline[..lln].to_vec();
    let pos = bad.iter().position(|&b| b == b'\t').unwrap() + 10;
    bad[pos] = b'X';
    r.ok("reject non numeric", parse_history_line(&bad).is_none());
    let mut badlong = Vec::new();
    badlong.extend_from_slice(b"v1\tlatency\tudp\t2027-01-02 20:00:00\t");
    badlong.extend_from_slice(&[b'a'; 65]);
    badlong.extend_from_slice(b"\t53\t1\t1\t0\t0\t0\t0\t0\t0\t0\t1\t0");
    r.ok("reject target too long", parse_history_line(&badlong).is_none());
    r.ok("reject bad timestamp",
         parse_history_line(b"v1\tlatency\tudp\t2027-01-02\th\t53\t1\t1\t0\t0\t0\t0\t0\t0\t0\t1\t0").is_none());
    r.ok("reject bad kind",
         parse_history_line(b"v1\tspeed\tudp\t2027-01-02 20:00:00\th\t53\t1\t1\t0\t0\t0\t0\t0\t0\t0\t1\t0").is_none());
    r.ok("reject overflow",
         parse_history_line(b"v1\tlatency\tudp\t2027-01-02 20:00:00\th\t70000\t1\t1\t0\t0\t0\t0\t0\t0\t0\t1\t0").is_none());

    // ---- append_history compaction ---------------------------------------
    let mut hist = [0u8; HISTORY_FILE_MAX];
    let n1 = append_history(b"", &lat, 40, &mut hist);
    r.ok("append first", n1 > 0 && parse_history_line(&hist[..n1 - 1]).is_some());
    let mut two = Vec::from(&hist[..n1]);
    // corrupt line before valid
    let mut with_garbage = b"garbage line\n".to_vec();
    with_garbage.extend_from_slice(&two);
    let n2 = append_history(&with_garbage, &lan, 40, &mut hist);
    r.ok("append ignores garbage", n2 > 0);
    let text = core::str::from_utf8(&hist[..n2]).unwrap();
    r.eq("append 2 valid lines", text.lines().count(), 2);
    r.ok("append newest is lan", parse_history_line(text.lines().nth(1).unwrap().as_bytes()).unwrap() == lan);
    two = hist[..n2].to_vec();

    // max_records=2 keeps only previous newest + new record
    let n3 = append_history(&two, &up, 2, &mut hist);
    let text3 = core::str::from_utf8(&hist[..n3]).unwrap();
    r.eq("max2 line count", text3.lines().count(), 2);
    r.ok("max2 drops oldest", parse_history_line(text3.lines().next().unwrap().as_bytes()).unwrap() == lan);
    r.ok("max2 newest", parse_history_line(text3.lines().nth(1).unwrap().as_bytes()).unwrap() == up);

    // too small output buffer -> 0
    let mut tiny = [0u8; 8];
    r.eq("append tiny buffer", append_history(b"", &lat, 40, &mut tiny), 0);
    r.eq("append max0", append_history(b"", &lat, 0, &mut hist), 0);

    // 45 existing records, keep max 32 -> last 31 + new = 32
    let mut many = Vec::new();
    for seq in 0..45u64 {
        let mut rrec = lat;
        rrec.port = (5000 + seq) as u16;
        let mut lb = [0u8; 256];
        let l = format_history_line(&rrec, &mut lb);
        many.extend_from_slice(&lb[..l]);
        many.push(b'\n');
    }
    let n4 = append_history(&many, &up, 32, &mut hist);
    let text4 = core::str::from_utf8(&hist[..n4]).unwrap();
    r.eq("keep32 count", text4.lines().count(), 32);
    let first = parse_history_line(text4.lines().next().unwrap().as_bytes()).unwrap();
    r.eq("keep32 first retained port", first.port, 5000 + 45 - 31);
    let last = parse_history_line(text4.lines().last().unwrap().as_bytes()).unwrap();
    r.ok("keep32 last is new", last == up);

    // history view formatting
    let mut view = [0u8; 512];
    let vn = format_history_view(&lat, &mut view);
    let vs = core::str::from_utf8(&view[..vn]).unwrap();
    r.ok("view starts stamp+kind", vs.starts_with("2027-01-02 20:00:00 latency target=223.5.5.5:53 "));
    let vn = format_history_view(&lan, &mut view);
    let vs = core::str::from_utf8(&view[..vn]).unwrap();
    r.ok("lan view", vs.starts_with("2027-01-02 20:00:00 lan-down target=192.168.1.20:8080 "));

    // small output buffer formatting fails cleanly
    let mut small = [0u8; 10];
    r.eq("summary too small", format_latency_summary(&lat, &mut small), 0);
    r.eq("view too small", format_history_view(&lat, &mut small), 0);
    r.eq("history line too small", format_history_line(&lat, &mut small), 0);

    println!("netspeed-selftest: {} checks, {} failures", r.checks, r.fails);
    if r.fails != 0 { std::process::exit(1); }
}
