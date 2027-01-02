//! Novus OS - resource monitor chart core.
//!
//! Pure, allocation-free sampling and chart math shared by the resmon chart
//! panel and the host self-test. The kernel exposes cumulative counters
//! (`sinfo::Monitor`); `Tracker` turns two observations into current CPU%,
//! memory%, and KiB/s rates for disk and network, while `History` keeps a
//! short rolling window in chronological order and `chart_points` maps a
//! series to pixel coordinates for the line renderer.

#![allow(dead_code)]

/// Rolling chart window. Four charts share the WM shape budget (120 shapes):
/// 3 (page) + 4*2 (cards) + 4*2 (graph frame/grid) + 6*(HISTORY-1) segments
/// = 115 shapes at 17 samples, leaving five spare shapes for a single-point
/// marker before the second sample arrives.
pub const HISTORY: usize = 17;

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Sample {
    pub cpu_pct: u8,
    pub mem_pct: u8,
    pub disk_r_kib: u32,
    pub disk_w_kib: u32,
    pub net_rx_kib: u32,
    pub net_tx_kib: u32,
}

impl Sample {
    pub const ZERO: Sample = Sample {
        cpu_pct: 0,
        mem_pct: 0,
        disk_r_kib: 0,
        disk_w_kib: 0,
        net_rx_kib: 0,
        net_tx_kib: 0,
    };
}

/// Cumulative counters read from one sysinfo monitor reply.
#[derive(Clone, Copy, Default)]
pub struct Counters {
    pub uptime: u64,
    pub cpu_busy_ticks: u64,
    pub mem_total_kb: u64,
    pub mem_free_kb: u64,
    pub disk_read_bytes: u64,
    pub disk_write_bytes: u64,
    pub net_rx_bytes: u64,
    pub net_tx_bytes: u64,
    pub cpu_count: u32,
    pub net_speed_mbps: u32,
    pub net_link: u8,
    pub net_state: u8,
}

/// Current chart reading plus the slower-moving metadata the panel shows.
#[derive(Clone, Copy, Default)]
pub struct Reading {
    pub sample: Sample,
    pub mem_used_kb: u64,
    pub mem_total_kb: u64,
    pub cpu_count: u32,
    pub net_speed_mbps: u32,
    pub net_link: bool,
    pub net_state: u8,
}

pub fn mem_pct(used_kb: u64, total_kb: u64) -> u8 {
    if total_kb == 0 {
        return 0;
    }
    let used = used_kb.min(total_kb);
    ((used as u128 * 100 / total_kb as u128).min(100)) as u8
}

pub fn cpu_pct(busy_delta: u64, dt_ticks: u64) -> u32 {
    if dt_ticks == 0 {
        return 0;
    }
    ((busy_delta as u128 * 100 / dt_ticks as u128).min(100)) as u32
}

/// Bytes transferred during `dt_ticks` -> KiB/s. The scheduler tick is
/// 10 ms (100 ticks/s), the same convention taskman uses.
pub fn bytes_to_kib_per_s(delta_bytes: u64, dt_ticks: u64) -> u32 {
    if dt_ticks == 0 || delta_bytes == 0 {
        return 0;
    }
    let denom = dt_ticks as u128 * 1024;
    if denom == 0 {
        return 0;
    }
    (delta_bytes as u128 * 100 / denom).min(u32::MAX as u128) as u32
}

/// First observation establishes the baseline; every later observation
/// derives a sample from the deltas since the previous one.
pub struct Tracker {
    prev: Option<Counters>,
    last: Reading,
}

impl Tracker {
    pub const fn new() -> Tracker {
        Tracker {
            prev: None,
            last: Reading {
                sample: Sample::ZERO,
                mem_used_kb: 0,
                mem_total_kb: 0,
                cpu_count: 1,
                net_speed_mbps: 0,
                net_link: false,
                net_state: 0,
            },
        }
    }

    pub fn reset(&mut self) {
        self.prev = None;
        self.last = Tracker::new().last;
    }

    pub fn last(&self) -> Reading {
        self.last
    }

    pub fn observe(&mut self, c: Counters) -> Reading {
        let mem_total = c.mem_total_kb;
        let mem_used = mem_total.saturating_sub(c.mem_free_kb);
        let mut s = Sample {
            mem_pct: mem_pct(mem_used, mem_total),
            ..Sample::ZERO
        };
        if let Some(p) = self.prev {
            let dt = c.uptime.saturating_sub(p.uptime);
            if dt != 0 {
                s.cpu_pct = cpu_pct(
                    c.cpu_busy_ticks.saturating_sub(p.cpu_busy_ticks),
                    dt,
                ) as u8;
                s.disk_r_kib = bytes_to_kib_per_s(
                    c.disk_read_bytes.saturating_sub(p.disk_read_bytes),
                    dt,
                );
                s.disk_w_kib = bytes_to_kib_per_s(
                    c.disk_write_bytes.saturating_sub(p.disk_write_bytes),
                    dt,
                );
                s.net_rx_kib = bytes_to_kib_per_s(
                    c.net_rx_bytes.saturating_sub(p.net_rx_bytes),
                    dt,
                );
                s.net_tx_kib = bytes_to_kib_per_s(
                    c.net_tx_bytes.saturating_sub(p.net_tx_bytes),
                    dt,
                );
            }
        }
        self.prev = Some(c);
        let r = Reading {
            sample: s,
            mem_used_kb: mem_used,
            mem_total_kb: mem_total,
            cpu_count: c.cpu_count.max(1),
            net_speed_mbps: c.net_speed_mbps,
            net_link: c.net_link != 0,
            net_state: c.net_state,
        };
        self.last = r;
        r
    }
}

/// Rolling window ordered oldest -> newest. Push overwrites the oldest
/// entry once full, so rendering never allocates or copies a ring.
#[derive(Clone, Copy)]
pub struct History {
    samples: [Sample; HISTORY],
    head: usize,
    count: usize,
}

impl History {
    pub const fn new() -> History {
        History {
            samples: [Sample::ZERO; HISTORY],
            head: 0,
            count: 0,
        }
    }

    pub fn clear(&mut self) {
        self.samples = [Sample::ZERO; HISTORY];
        self.head = 0;
        self.count = 0;
    }

    pub fn len(&self) -> usize {
        self.count
    }

    pub fn push(&mut self, s: Sample) {
        self.samples[self.head] = s;
        self.head = (self.head + 1) % HISTORY;
        if self.count < HISTORY {
            self.count += 1;
        }
    }

    /// Copy the live samples into chronological (oldest first) order.
    pub fn ordered(&self) -> ([Sample; HISTORY], usize) {
        let mut out = [Sample::ZERO; HISTORY];
        if self.count == 0 {
            return (out, 0);
        }
        let start = (self.head + HISTORY - self.count) % HISTORY;
        for i in 0..self.count {
            out[i] = self.samples[(start + i) % HISTORY];
        }
        (out, self.count)
    }

    fn max_metric(&self, pick: fn(&Sample) -> u32) -> u32 {
        if self.count == 0 {
            return 0;
        }
        let start = (self.head + HISTORY - self.count) % HISTORY;
        let mut best = 0u32;
        for i in 0..self.count {
            let v = pick(&self.samples[(start + i) % HISTORY]);
            if v > best {
                best = v;
            }
        }
        best
    }

    pub fn peak_cpu(&self) -> u32 {
        self.max_metric(|s| s.cpu_pct as u32)
    }
    pub fn peak_mem(&self) -> u32 {
        self.max_metric(|s| s.mem_pct as u32)
    }
    pub fn peak_disk_r(&self) -> u32 {
        self.max_metric(|s| s.disk_r_kib)
    }
    pub fn peak_disk_w(&self) -> u32 {
        self.max_metric(|s| s.disk_w_kib)
    }
    pub fn peak_net_rx(&self) -> u32 {
        self.max_metric(|s| s.net_rx_kib)
    }
    pub fn peak_net_tx(&self) -> u32 {
        self.max_metric(|s| s.net_tx_kib)
    }
}

/// Smallest power-of-two ceiling (minimum 4) for a rate chart axis.
/// Values above 1 GiB/s are returned unchanged rather than overflowing.
pub fn axis_scale(max: u32) -> u32 {
    if max <= 4 {
        return 4;
    }
    let mut s = 4u32;
    while s < max && s < (1u32 << 30) {
        s <<= 1;
    }
    if s < max {
        max
    } else {
        s
    }
}

/// Map `vals[0..count]` (oldest -> newest) into `width` x `height` plot
/// coordinates: x spans 0..=width-1, y is inverted so 0 is at the bottom.
/// Values above `max` are clamped to the top edge. Returns point count.
pub fn chart_points(
    vals: &[u32; HISTORY],
    count: usize,
    width: i16,
    height: i16,
    max: u32,
    out: &mut [(i16, i16); HISTORY],
) -> usize {
    if width <= 0 || height <= 0 {
        return 0;
    }
    let n = count.min(HISTORY).min(out.len());
    if n == 0 {
        return 0;
    }
    let maxv = max.max(1);
    let top = height.saturating_sub(1);
    for i in 0..n {
        let x = if n == 1 {
            width - 1
        } else {
            (i as i32 * (width as i32 - 1) / (n as i32 - 1)) as i16
        };
        let v = vals[i].min(maxv) as u64;
        let y = top - (v * top as u64 / maxv as u64) as i16;
        out[i] = (x, y);
    }
    n
}
