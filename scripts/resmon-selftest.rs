//! Host regression for `apps/src/resmon_core.rs`: cumulative-counter deltas,
//! rolling history ordering/peaks, axis scaling and line-chart mapping.
//!
//! Run via scripts/resmon-selftest.sh.

#[path = "../apps/src/resmon_core.rs"]
mod resmon_core;

use resmon_core::{
    axis_scale, bytes_to_kib_per_s, chart_points, cpu_pct, mem_pct, Counters, History, Sample,
    Tracker, HISTORY,
};

struct Runner {
    checks: u32,
    fails: u32,
}

impl Runner {
    fn new() -> Runner {
        Runner { checks: 0, fails: 0 }
    }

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

fn sample(cpu: u8, mem: u8, dr: u32, dw: u32, rx: u32, tx: u32) -> Sample {
    Sample {
        cpu_pct: cpu,
        mem_pct: mem,
        disk_r_kib: dr,
        disk_w_kib: dw,
        net_rx_kib: rx,
        net_tx_kib: tx,
    }
}

fn counters(t: u64) -> Counters {
    Counters {
        uptime: t,
        cpu_busy_ticks: 1000,
        mem_total_kb: 4096 * 1024,
        mem_free_kb: 2048 * 1024,
        disk_read_bytes: 10_000,
        disk_write_bytes: 20_000,
        net_rx_bytes: 30_000,
        net_tx_bytes: 40_000,
        cpu_count: 4,
        net_speed_mbps: 1000,
        net_link: 1,
        net_state: 2,
    }
}

fn main() {
    let mut r = Runner::new();

    /* ---- percentage and rate math ------------------------------------- */
    r.eq("mem_pct zero total", mem_pct(100, 0), 0);
    r.eq("mem_pct empty", mem_pct(0, 100), 0);
    r.eq("mem_pct half", mem_pct(50, 100), 50);
    r.eq("mem_pct full", mem_pct(100, 100), 100);
    r.eq("mem_pct third floors", mem_pct(1, 3), 33);
    r.eq("mem_pct clamps used > total", mem_pct(200, 100), 100);
    r.eq("mem_pct huge values", mem_pct(u64::MAX, u64::MAX), 100);
    r.eq("mem_pct huge half floors", mem_pct(u64::MAX / 2, u64::MAX), 49);

    r.eq("cpu_pct zero dt", cpu_pct(50, 0), 0);
    r.eq("cpu_pct zero busy", cpu_pct(0, 100), 0);
    r.eq("cpu_pct half", cpu_pct(50, 100), 50);
    r.eq("cpu_pct full", cpu_pct(100, 100), 100);
    r.eq("cpu_pct clamped", cpu_pct(250, 100), 100);
    r.eq("cpu_pct rounding", cpu_pct(1, 3), 33);
    r.eq("cpu_pct huge", cpu_pct(u64::MAX, u64::MAX), 100);

    r.eq("kib zero dt", bytes_to_kib_per_s(1024 * 1024, 0), 0);
    r.eq("kib zero bytes", bytes_to_kib_per_s(0, 100), 0);
    r.eq("kib 1 MiB in 1 s", bytes_to_kib_per_s(1024 * 1024, 100), 1024);
    r.eq("kib 2 MiB in 1 s", bytes_to_kib_per_s(2 * 1024 * 1024, 100), 2048);
    r.eq("kib 1 KiB in 1 s", bytes_to_kib_per_s(1024, 100), 1);
    r.eq("kib sub-KiB floors", bytes_to_kib_per_s(512, 100), 0);
    r.eq("kib 1 MiB in 0.5 s", bytes_to_kib_per_s(1024 * 1024, 50), 2048);
    r.eq("kib 1 MiB in 2 s", bytes_to_kib_per_s(1024 * 1024, 200), 512);
    r.eq("kib huge clamps", bytes_to_kib_per_s(u64::MAX, 1), u32::MAX);

    /* ---- Tracker: baseline then deltas --------------------------------- */
    let mut tr = Tracker::new();
    let r0 = tr.observe(counters(1000));
    r.eq("first cpu 0", r0.sample.cpu_pct, 0);
    r.eq("first mem 50", r0.sample.mem_pct, 50);
    r.eq("first disk r 0", r0.sample.disk_r_kib, 0);
    r.eq("first disk w 0", r0.sample.disk_w_kib, 0);
    r.eq("first net rx 0", r0.sample.net_rx_kib, 0);
    r.eq("first net tx 0", r0.sample.net_tx_kib, 0);
    r.eq("mem used kb", r0.mem_used_kb, 2048 * 1024);
    r.eq("mem total kb", r0.mem_total_kb, 4096 * 1024);
    r.eq("cpu count", r0.cpu_count, 4);
    r.eq("net speed", r0.net_speed_mbps, 1000);
    r.ok("net link on", r0.net_link);
    r.eq("net state", r0.net_state, 2);

    let mut c1 = counters(1100); /* +1.0 s */
    c1.cpu_busy_ticks += 50;
    c1.mem_free_kb = 1024 * 1024; /* now 75% used */
    c1.disk_read_bytes += 2 * 1024 * 1024;
    c1.disk_write_bytes += 1024 * 1024;
    c1.net_rx_bytes += 512 * 1024;
    c1.net_tx_bytes += 4 * 1024 * 1024;
    let r1 = tr.observe(c1);
    r.eq("delta cpu 50%", r1.sample.cpu_pct, 50);
    r.eq("delta mem 75%", r1.sample.mem_pct, 75);
    r.eq("delta disk read", r1.sample.disk_r_kib, 2048);
    r.eq("delta disk write", r1.sample.disk_w_kib, 1024);
    r.eq("delta net rx", r1.sample.net_rx_kib, 512);
    r.eq("delta net tx", r1.sample.net_tx_kib, 4096);
    r.eq("last reflects reading", tr.last().sample.cpu_pct, 50);

    /* Same uptime: no division by zero, rates collapse to zero. */
    let mut c2 = c1;
    c2.cpu_busy_ticks += 99;
    c2.disk_read_bytes += 1024 * 1024;
    let r2 = tr.observe(c2);
    r.eq("zero-dt cpu 0", r2.sample.cpu_pct, 0);
    r.eq("zero-dt disk 0", r2.sample.disk_r_kib, 0);
    r.eq("zero-dt mem still computed", r2.sample.mem_pct, 75);
    /* The zero-dt observation becomes the new baseline. */
    let mut c3 = c2;
    c3.uptime += 50;
    c3.cpu_busy_ticks += 25;
    c3.net_rx_bytes += 1024 * 1024;
    let r3 = tr.observe(c3);
    r.eq("post-zero-dt cpu", r3.sample.cpu_pct, 50);
    r.eq("post-zero-dt net", r3.sample.net_rx_kib, 2048);

    /* Counter reset / wrap must not panic or produce bogus deltas. */
    let mut c4 = c3;
    c4.uptime += 100;
    c4.disk_read_bytes = 100;
    c4.net_tx_bytes = 0;
    let r4 = tr.observe(c4);
    r.eq("wrapped disk rate 0", r4.sample.disk_r_kib, 0);
    r.eq("wrapped net rate 0", r4.sample.net_tx_kib, 0);

    /* Zero totals and zero cpu_count are sanitised. */
    let mut tr2 = Tracker::new();
    let z = tr2.observe(Counters::default());
    r.eq("zero total mem pct", z.sample.mem_pct, 0);
    r.eq("zero cpu_count clamped to 1", z.cpu_count, 1);
    r.ok("zero link off", !z.net_link);

    /* Reset drops the baseline and metadata, keeping subsequent math sane. */
    tr.reset();
    r.eq("reset last sample zero", tr.last().sample.mem_pct, 0);
    let rb = tr.observe(counters(5000));
    r.eq("after reset baseline cpu 0", rb.sample.cpu_pct, 0);
    let mut c5 = counters(5100);
    c5.cpu_busy_ticks += 10;
    let rc = tr.observe(c5);
    r.eq("after reset delta cpu", rc.sample.cpu_pct, 10);

    /* ---- History: winding, ordering, peaks, clear --------------------- */
    let mut h = History::new();
    r.eq("empty len", h.len(), 0);
    let (ord, n) = h.ordered();
    r.eq("empty ordered count", n, 0);
    r.eq("empty ordered zero", ord[0], Sample::ZERO);
    r.eq("empty peak cpu", h.peak_cpu(), 0);
    r.eq("empty peak mem", h.peak_mem(), 0);
    r.eq("empty peak disk r", h.peak_disk_r(), 0);
    r.eq("empty peak disk w", h.peak_disk_w(), 0);
    r.eq("empty peak net rx", h.peak_net_rx(), 0);
    r.eq("empty peak net tx", h.peak_net_tx(), 0);

    let s0 = sample(10, 20, 100, 200, 300, 400);
    h.push(s0);
    r.eq("one len", h.len(), 1);
    let (ord, n) = h.ordered();
    r.eq("one count", n, 1);
    r.eq("one sample", ord[0], s0);
    r.eq("one peak cpu", h.peak_cpu(), 10);
    r.eq("one peak net tx", h.peak_net_tx(), 400);

    for i in 1..HISTORY as u32 {
        h.push(sample((i % 100) as u8, 50, i * 10, i * 20, i * 30, i * 40));
    }
    r.eq("full len", h.len(), HISTORY);
    let (ord, n) = h.ordered();
    r.eq("full count", n, HISTORY);
    r.eq("oldest first", ord[0], s0);
    r.eq("newest last", ord[HISTORY - 1], sample(16, 50, 160, 320, 480, 640));
    r.eq("peak cpu skips older peak", h.peak_cpu(), 16);
    r.eq("peak mem full", h.peak_mem(), 50);
    r.eq("peak disk r full", h.peak_disk_r(), 160);
    r.eq("peak disk w full", h.peak_disk_w(), 320);
    r.eq("peak net rx full", h.peak_net_rx(), 480);
    r.eq("peak net tx full", h.peak_net_tx(), 640);

    /* One more push overwrites the oldest; window slides by one. */
    let newest = sample(99, 1, 5, 6, 7, 8);
    h.push(newest);
    r.eq("wrap len stays", h.len(), HISTORY);
    let (ord, _) = h.ordered();
    r.eq("wrap dropped oldest", ord[0], sample(1, 50, 10, 20, 30, 40));
    r.eq("wrap newest last", ord[HISTORY - 1], newest);
    r.eq("wrap peak updated", h.peak_cpu(), 99);

    h.clear();
    r.eq("clear len", h.len(), 0);
    r.eq("clear peak", h.peak_disk_w(), 0);

    /* ---- axis scaling -------------------------------------------------- */
    r.eq("scale 0", axis_scale(0), 4);
    r.eq("scale 1", axis_scale(1), 4);
    r.eq("scale 4", axis_scale(4), 4);
    r.eq("scale 5", axis_scale(5), 8);
    r.eq("scale 8", axis_scale(8), 8);
    r.eq("scale 9", axis_scale(9), 16);
    r.eq("scale 16", axis_scale(16), 16);
    r.eq("scale 17", axis_scale(17), 32);
    r.eq("scale 100", axis_scale(100), 128);
    r.eq("scale 1000", axis_scale(1000), 1024);
    r.eq("scale 1024", axis_scale(1024), 1024);
    r.eq("scale 1025", axis_scale(1025), 2048);
    r.eq("scale 2^30", axis_scale(1 << 30), 1 << 30);
    r.eq("scale above 2^30 unchanged", axis_scale((1 << 30) + 1), (1 << 30) + 1);
    r.eq("scale u32::MAX unchanged", axis_scale(u32::MAX), u32::MAX);

    /* ---- chart_points: coordinate mapping ----------------------------- */
    let mut out = [(0i16, 0i16); HISTORY];
    let mut vals = [0u32; HISTORY];
    r.eq("plot zero width", chart_points(&vals, 1, 0, 10, 100, &mut out), 0);
    r.eq("plot zero height", chart_points(&vals, 1, 10, 0, 100, &mut out), 0);
    r.eq("plot zero count", chart_points(&vals, 0, 100, 50, 100, &mut out), 0);

    /* A single point sits at the right edge, on the bottom when zero. */
    r.eq("plot one returns one", chart_points(&vals, 1, 100, 50, 100, &mut out), 1);
    r.eq("plot one right edge x", out[0].0, 99);
    r.eq("plot one bottom y", out[0].1, 49);

    vals[0] = 50;
    chart_points(&vals, 1, 100, 50, 100, &mut out);
    r.eq("plot one mid y", out[0].1, 25);

    /* Two points: full width, bottom to top. */
    vals[0] = 0;
    vals[1] = 100;
    r.eq("plot two returns two", chart_points(&vals, 2, 101, 51, 100, &mut out), 2);
    r.eq("plot low x", out[0].0, 0);
    r.eq("plot low y", out[0].1, 50);
    r.eq("plot high x", out[1].0, 100);
    r.eq("plot high y", out[1].1, 0);

    /* Three points: evenly spaced x, linear y. */
    let mut v3 = [0u32; HISTORY];
    v3[0] = 0;
    v3[1] = 50;
    v3[2] = 100;
    r.eq("plot three count", chart_points(&v3, 3, 101, 51, 100, &mut out), 3);
    r.eq("plot three x0", out[0].0, 0);
    r.eq("plot three x1", out[1].0, 50);
    r.eq("plot three x2", out[2].0, 100);
    r.eq("plot three y0", out[0].1, 50);
    r.eq("plot three y1", out[1].1, 25);
    r.eq("plot three y2", out[2].1, 0);

    /* Values over the scale clamp to the top edge. */
    vals[1] = 500;
    chart_points(&vals, 2, 101, 51, 100, &mut out);
    r.eq("plot over-max clamps top", out[1].1, 0);

    /* max == 0 is treated as 1 so no division by zero. */
    let mut vz = [0u32; HISTORY];
    vz[0] = 1;
    r.eq("plot zero max safe", chart_points(&vz, 1, 50, 50, 0, &mut out), 1);
    r.eq("plot zero max top", out[0].1, 0);
    vz[0] = 0;
    chart_points(&vz, 1, 50, 50, 0, &mut out);
    r.eq("plot zero max bottom", out[0].1, 49);

    /* Degenerate 1-px dimensions must stay in bounds. */
    r.eq("plot 1px height", chart_points(&v3, 3, 101, 1, 100, &mut out), 3);
    r.ok("plot 1px height y=0", out[0].1 == 0 && out[1].1 == 0 && out[2].1 == 0);
    r.eq("plot 1px width", chart_points(&v3, 3, 1, 51, 100, &mut out), 3);
    r.ok("plot 1px width x=0", out[0].0 == 0 && out[1].0 == 0 && out[2].0 == 0);

    /* Counts above HISTORY clamp to the ring capacity. */
    let big = [10u32; HISTORY];
    r.eq("plot clamps count", chart_points(&big, 999, 100, 50, 100, &mut out), HISTORY);

    /* Realistic wide plot: x monotonic, y within [0, h-1]. */
    let mut vr = [0u32; HISTORY];
    for i in 0..HISTORY {
        vr[i] = ((i * 7 + 13) % 101) as u32;
    }
    let count = chart_points(&vr, HISTORY, 260, 90, 100, &mut out);
    r.eq("plot full window count", count, HISTORY);
    r.ok("plot x monotonic", (0..HISTORY - 1).all(|i| out[i].0 < out[i + 1].0));
    r.ok("plot x range", out[0].0 == 0 && out[HISTORY - 1].0 == 259);
    r.ok("plot y range", out[..HISTORY].iter().all(|p| p.1 >= 0 && p.1 < 90));

    println!(
        "resmon-selftest: {} checks, {} failed",
        r.checks, r.fails
    );
    if r.fails != 0 {
        std::process::exit(1);
    }
}
