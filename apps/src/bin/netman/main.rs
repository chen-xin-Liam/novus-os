//! Novus OS - network diagnostics panel (M10, extended in batch 715).
//!
//! Three tabs share one window:
//!   - 状态: link / DHCP lease / counters and the live ping, TCP echo and
//!     NCSI tests;
//!   - ARP 表: every live ARP cache entry with MAC, remaining TTL, hit count
//!     and gateway marker, plus a button to flush the ARP cache;
//!   - 路由表: the connected/default routing table, the next-hop route cache
//!     and counters, with a button to refresh (invalidate) the route cache.
//!
//! Keys: 1/2/3 switch tab, F5 refresh, Esc closes a menu.

#![no_std]
#![no_main]

use novus_apps::{ipc, sinfo, sys, ui, wm};

const W: i16 = 520;
const H: i16 = 560;
const TAB_Y: i16 = 32;
const TAB_W: i16 = 110;
const TAB_H: i16 = 26;
const TAB_STEP: i16 = 116;
const BTN_Y: i16 = 506;
const BTN_H: i16 = 28;
const NOTE_Y: i16 = 540;

const TAB_STATUS: u8 = 0;
const TAB_ARP: u8 = 1;
const TAB_ROUTE: u8 = 2;

/// Bottom button row (kept in step with the click hit tests).
fn btn_y() -> i16 { ui::px(BTN_Y) }

fn ip_str(ip: u32, buf: &mut [u8; 16]) -> &str {
    let mut n = 0;
    let mut part = 0;
    while part < 4 {
        let v = (ip >> (part * 8)) & 0xFF;
        let mut digits = [0u8; 3];
        let mut d = 0;
        let mut x = v;

        if x == 0 {
            digits[0] = b'0';
            d = 1;
        } else {
            while x > 0 {
                digits[d] = b'0' + (x % 10) as u8;
                x /= 10;
                d += 1;
            }
            digits[..d].reverse();
        }
        for i in 0..d {
            buf[n] = digits[i];
            n += 1;
        }
        if part < 3 {
            buf[n] = b'.';
            n += 1;
        }
        part += 1;
    }
    core::str::from_utf8(&buf[..n]).unwrap_or("")
}

fn mac_str<'a>(mac: &[u8; 6], out: &'a mut [u8; 17]) -> &'a str {
    const HEX: &[u8; 16] = b"0123456789ABCDEF";

    for i in 0..6 {
        out[i * 3] = HEX[(mac[i] >> 4) as usize];
        out[i * 3 + 1] = HEX[(mac[i] & 0x0F) as usize];
        if i < 5 {
            out[i * 3 + 2] = b':';
        }
    }
    core::str::from_utf8(&out[..17]).unwrap_or("")
}

fn fmt_secs(b: &mut ui::Buf, ms: u32) {
    b.num(ms / 1000).s(".").num((ms % 1000) / 100).s("s");
}

fn ping_gateway(port: u64, gw: u32) -> &'static str {
    if gw == 0 {
        return ui::l("尚未設定閘道", "No gateway configured");
    }
    match sinfo::ping(port, gw) {
        Some(0) => ui::l("正在檢查閘道", "Checking gateway"),
        _ => ui::l("無法發出 ping，請檢查網路設定", "Cannot ping. Check network settings."),
    }
}

fn link_name(link: u8) -> &'static str {
    match link {
        sinfo::LINK_ETHER => "以太网",
        sinfo::LINK_FIBER => "光纤/SFP",
        sinfo::LINK_WIFI => "无线",
        _ => "未知",
    }
}

fn state_name(state: u8) -> &'static str {
    match state {
        1 => "已连接",
        2 => "无驱动",
        _ => "未连接",
    }
}

/// The kernel latches one NCSI verdict: 1..3 are stages in flight, 4 is a
/// reachable internet and 5..9 name the stage that failed.
fn ncsi_name(state: u8) -> &'static str {
    match state {
        1 => "解析域名…",
        2 => "建立连接…",
        3 => "读取响应…",
        4 => "已连接互联网",
        5 => "无网络设备",
        6 => "DNS 解析失败",
        7 => "TCP 连接失败",
        8 => "HTTP 响应异常",
        9 => "检测超时",
        _ => "未检测",
    }
}

fn card(w: &mut wm::Win, y: i16, h: i16, title: &str) {
    w.fill(ui::px(10), ui::px(y), ui::cw() - ui::px(20), ui::px(h), ui::card_bg());
    w.frame(ui::px(10), ui::px(y), ui::cw() - ui::px(20), ui::px(h), ui::line());
    w.text(ui::px(24), ui::px(y) + ui::px(10), ui::text(), title);
}

fn kv(w: &mut wm::Win, y: i16, key: &str, value: &str) {
    w.text(ui::px(24), ui::px(y), ui::dim(), key);
    w.text(ui::px(110), ui::px(y), ui::text(), value);
}

fn summary(w: &mut wm::Win, text: &str) {
    w.fill(ui::px(10), ui::px(66), ui::cw() - ui::px(20), ui::px(34), ui::card_bg());
    w.frame(ui::px(10), ui::px(66), ui::cw() - ui::px(20), ui::px(34), ui::line());
    w.text(ui::px(22), ui::px(75), ui::dim(), text);
}

fn button(w: &mut wm::Win, x: i16, wd: i16, label: &str) {
    w.fill(ui::px(x), btn_y(), ui::px(wd), ui::px(BTN_H), ui::row_sel());
    w.frame(ui::px(x), btn_y(), ui::px(wd), ui::px(BTN_H), ui::accent());
    w.text(ui::px(x + 10), btn_y() + ui::px(6), ui::text(), label);
}

fn in_rect(mx: i32, my: i32, x: i16, y: i16, w: i16, h: i16) -> bool {
    let x0 = ui::px(x) as i32;
    let y0 = ui::px(y) as i32;
    let x1 = x0 + ui::px(w) as i32;
    let y1 = y0 + ui::px(h) as i32;
    mx >= x0 && mx < x1 && my >= y0 && my < y1
}

fn zero_stats() -> sinfo::NetDiagStats {
    sinfo::NetDiagStats {
        arp_entries: 0, arp_capacity: 0, arp_hits: 0, arp_misses: 0,
        arp_learns: 0, arp_expired: 0, arp_evictions: 0, arp_flushes: 0,
        route_entries: 0, route_capacity: 0, route_cache_entries: 0,
        route_cache_capacity: 0, route_hits: 0, route_misses: 0,
        route_flushes: 0, route_rebuilds: 0, route_generation: 0, reserved: 0,
    }
}

struct DiagData {
    arp: [Option<sinfo::ArpInfo>; 8],
    arp_n: usize,
    routes: [Option<sinfo::RouteInfo>; 4],
    routes_n: usize,
    rcache: [Option<sinfo::RouteInfo>; 8],
    rcache_n: usize,
    stats: sinfo::NetDiagStats,
}

impl DiagData {
    fn new() -> DiagData {
        DiagData {
            arp: [None; 8],
            arp_n: 0,
            routes: [None; 4],
            routes_n: 0,
            rcache: [None; 8],
            rcache_n: 0,
            stats: zero_stats(),
        }
    }
}

fn fetch_arp(port: u64, d: &mut DiagData) {
    d.arp = [None; 8];
    d.arp_n = 0;
    let mut off = 0u32;
    let mut guard = 0u32;
    while guard < 8 {
        guard += 1;
        let Some(r) = sinfo::netdiag_arp(port, off) else { break };
        if r.status != sinfo::NETDIAG_STATUS_OK {
            break;
        }
        let n = r.n as usize;
        for i in 0..n {
            if d.arp_n < 8 {
                if let Some(e) = r.arp(i) {
                    d.arp[d.arp_n] = Some(e);
                    d.arp_n += 1;
                }
            }
        }
        off += n as u32;
        if n == 0 || off >= r.total as u32 {
            break;
        }
    }
}

fn fetch_routes(port: u64, d: &mut DiagData) {
    d.routes = [None; 4];
    d.routes_n = 0;
    let mut off = 0u32;
    let mut guard = 0u32;
    while guard < 8 {
        guard += 1;
        let Some(r) = sinfo::netdiag_routes(port, off) else { break };
        if r.status != sinfo::NETDIAG_STATUS_OK {
            break;
        }
        let n = r.n as usize;
        for i in 0..n {
            if d.routes_n < 4 {
                if let Some(e) = r.route(i) {
                    d.routes[d.routes_n] = Some(e);
                    d.routes_n += 1;
                }
            }
        }
        off += n as u32;
        if n == 0 || off >= r.total as u32 {
            break;
        }
    }
}

fn fetch_rcache(port: u64, d: &mut DiagData) {
    d.rcache = [None; 8];
    d.rcache_n = 0;
    let mut off = 0u32;
    let mut guard = 0u32;
    while guard < 8 {
        guard += 1;
        let Some(r) = sinfo::netdiag_rcache(port, off) else { break };
        if r.status != sinfo::NETDIAG_STATUS_OK {
            break;
        }
        let n = r.n as usize;
        for i in 0..n {
            if d.rcache_n < 8 {
                if let Some(e) = r.route(i) {
                    d.rcache[d.rcache_n] = Some(e);
                    d.rcache_n += 1;
                }
            }
        }
        off += n as u32;
        if n == 0 || off >= r.total as u32 {
            break;
        }
    }
}

fn refresh_diag(port: u64, d: &mut DiagData) {
    fetch_arp(port, d);
    fetch_routes(port, d);
    fetch_rcache(port, d);
    if let Some(s) = sinfo::netdiag_stats(port) {
        d.stats = s;
    }
}

fn draw_tabs(w: &mut wm::Win, tab: u8) {
    let labels = ["状态", "ARP 表", "路由表"];
    for i in 0..3u8 {
        let x = 12 + TAB_STEP * i as i16;
        let sel = tab == i;
        w.fill(ui::px(x), ui::px(TAB_Y), ui::px(TAB_W), ui::px(TAB_H),
               if sel { ui::row_sel() } else { ui::card_bg() });
        w.frame(ui::px(x), ui::px(TAB_Y), ui::px(TAB_W), ui::px(TAB_H),
                if sel { ui::accent() } else { ui::line() });
        w.text(ui::px(x + 12), ui::px(TAB_Y + 6),
               if sel { ui::text() } else { ui::dim() }, labels[i as usize]);
    }
    w.text(ui::px(372), ui::px(TAB_Y + 7), ui::dim(), "1/2/3 · F5 刷新");
}

fn draw_status(w: &mut wm::Win, n: &sinfo::Net, note: &str, menu: &ui::Menu) {
    let mut b = [0u8; 16];
    let mut m = [0u8; 16];
    let mut g = [0u8; 16];

    card(w, 68, 140, "链路");
    kv(w, 98, "类型", link_name(n.link));
    kv(w, 120, "型号", if n.model().is_empty() { "—" } else { n.model() });
    kv(w, 142, "状态", state_name(n.state));
    kv(w, 164, "速率", if n.speed_mbps >= 1000 { "1 Gbps" } else { "100 Mbps" });
    {
        let mut line = ui::Buf::new();

        line.num(n.ndev as u32);
        kv(w, 186, "设备数", line.str());
    }

    card(w, 216, 112, "地址");
    kv(w, 246, "IP", ip_str(n.ip, &mut b));
    kv(w, 268, "掩码", ip_str(n.mask, &mut m));
    kv(w, 290, "网关", ip_str(n.gw, &mut g));
    kv(w, 312, "DHCP", match n.dhcp {
        2 => "已获取租约",
        1 => "获取中…",
        3 => "超时（静态地址）",
        _ => "未启动",
    });

    card(w, 336, 80, "计数与测试");
    {
        let mut line = ui::Buf::new();

        line.s("收 ").num(n.rx_pkts as u32).s("  发 ").num(n.tx_pkts as u32)
            .s("  错 ").num((n.rx_err + n.tx_err) as u32);
        w.text(ui::px(24), ui::px(366), ui::dim(), line.str());
    }
    {
        let mut line = ui::Buf::new();

        line.s("Ping ");
        match n.ping_state {
            sinfo::PING_OK => {
                line.s("成功 ").num(n.rtt_ms).s(" ms");
            }
            sinfo::PING_ARP | sinfo::PING_SENT => {
                line.s("进行中…");
            }
            sinfo::PING_TIMEOUT => {
                line.s("超时");
            }
            _ => {
                line.s("未测试");
            }
        }
        w.text(ui::px(24), ui::px(386), ui::dim(), line.str());
    }

    card(w, 424, 68, "联网检测");
    kv(w, 454, "结果", ncsi_name(n.ncsi));
    {
        let mut line = ui::Buf::new();

        match n.ncsi {
            4 => {
                line.s("HTTP ").num(n.http_code as u32).s("  ").num(n.ncsi_ms).s(" ms");
            }
            1..=3 => {
                line.s("进行中 ").num(n.ncsi_ms).s(" ms");
            }
            5..=9 => {
                line.s("HTTP ").num(n.http_code as u32).s("  ").num(n.ncsi_ms).s(" ms");
            }
            _ => {
                line.s("ncsi.novus-os.ryzn.pro/connecttest.txt");
            }
        }
        w.text(ui::px(24), ui::px(474), ui::dim(), line.str());
    }

    button(w, 24, 110, "Ping 网关");
    button(w, 146, 130, "TCP 回显测试");
    button(w, 288, 110, "NCSI 检测");
    w.text(ui::px(24), ui::px(NOTE_Y), ui::dim(),
           if note.is_empty() { "1/2/3 切换页 · F5 刷新" } else { note });
    menu.draw(w);
    w.invalidate();
}

fn draw_arp(w: &mut wm::Win, d: &DiagData, note: &str, menu: &ui::Menu) {
    let mut sum = ui::Buf::new();
    sum.s("ARP 缓存 ").num(d.stats.arp_entries)
        .s("/").num(d.stats.arp_capacity)
        .s(" · 命中 ").num(d.stats.arp_hits)
        .s(" · 未中 ").num(d.stats.arp_misses)
        .s(" · 刷新 ").num(d.stats.arp_flushes).s(" 次");
    summary(w, sum.str());

    w.text(ui::px(24), ui::px(112), ui::dim(), "IP 地址");
    w.text(ui::px(150), ui::px(112), ui::dim(), "MAC 地址");
    w.text(ui::px(300), ui::px(112), ui::dim(), "剩余 TTL");
    w.text(ui::px(384), ui::px(112), ui::dim(), "命中");
    w.text(ui::px(432), ui::px(112), ui::dim(), "类型");
    w.shape(wm::OP_HLINE, ui::px(14), ui::px(133), ui::cw() - ui::px(28), 1, ui::line());

    if d.arp_n == 0 {
        w.text(ui::px(24), ui::px(180), ui::dim(), "ARP 缓存为空");
        w.text(ui::px(24), ui::px(204), ui::dim(), "访问网关或局域网设备后会自动学习");
    }
    for i in 0..d.arp_n {
        let Some(e) = d.arp[i] else { continue };
        let ry = 140 + (i as i16) * 36;
        if e.is_gateway() {
            w.fill(ui::px(14), ui::px(ry - 4), ui::cw() - ui::px(28), ui::px(30), ui::row_sel());
        }
        let mut ib = [0u8; 16];
        let mut mb = [0u8; 17];
        let ip = ip_str(e.ip, &mut ib);
        let mac = mac_str(&e.mac, &mut mb);
        w.text(ui::px(24), ui::px(ry), ui::text(), ip);
        w.text(ui::px(150), ui::px(ry), ui::text(), mac);

        let remain = e.ttl_ms.saturating_sub(e.age_ms);
        let mut tb = ui::Buf::new();
        fmt_secs(&mut tb, remain);
        w.text(ui::px(300), ui::px(ry), ui::text(), tb.str());
        if e.ttl_ms > 0 {
            let bw = ui::px(64) as i32;
            let fw = (bw * (remain.min(e.ttl_ms) as i32)) / (e.ttl_ms as i32);
            w.fill(ui::px(300), ui::px(ry + 21), ui::px(64), ui::px(3), ui::line());
            if fw > 0 {
                w.fill(ui::px(300), ui::px(ry + 21), fw as i16, ui::px(3), ui::accent());
            }
        }
        let mut hb = ui::Buf::new();
        hb.num(e.hits);
        w.text(ui::px(384), ui::px(ry), ui::dim(), hb.str());
        let kind = if e.is_gateway() { "网关" } else { "动态" };
        w.text(ui::px(432), ui::px(ry),
               if e.is_gateway() { ui::accent() } else { ui::text() }, kind);
    }

    button(w, 24, 110, "刷新列表");
    button(w, 146, 150, "清空 ARP 缓存");
    button(w, 300, 150, "刷新路由缓存");
    w.text(ui::px(24), ui::px(NOTE_Y), ui::dim(),
           if note.is_empty() { "ARP 缓存 30 秒过期 · 1/2/3 切换页" } else { note });
    menu.draw(w);
    w.invalidate();
}

fn draw_route(w: &mut wm::Win, d: &DiagData, note: &str, menu: &ui::Menu) {
    let mut sum = ui::Buf::new();
    sum.s("路由 ").num(d.stats.route_entries)
        .s(" · 缓存 ").num(d.stats.route_cache_entries)
        .s("/").num(d.stats.route_cache_capacity)
        .s(" · 命中 ").num(d.stats.route_hits)
        .s(" · 未中 ").num(d.stats.route_misses)
        .s(" · 刷新 ").num(d.stats.route_flushes);
    summary(w, sum.str());

    w.text(ui::px(24), ui::px(110), ui::accent(), "路由表");
    w.text(ui::px(24), ui::px(134), ui::dim(), "目标网络");
    w.text(ui::px(170), ui::px(134), ui::dim(), "网关");
    w.text(ui::px(294), ui::px(134), ui::dim(), "接口");
    w.text(ui::px(366), ui::px(134), ui::dim(), "跃点");
    w.text(ui::px(426), ui::px(134), ui::dim(), "类型");
    w.shape(wm::OP_HLINE, ui::px(14), ui::px(153), ui::cw() - ui::px(28), 1, ui::line());

    if d.routes_n == 0 {
        w.text(ui::px(24), ui::px(176), ui::dim(), "路由表为空（等待 DHCP 或网络配置）");
    }
    for i in 0..d.routes_n {
        let Some(e) = d.routes[i] else { continue };
        let ry = 160 + (i as i16) * 24;
        let mut db = [0u8; 16];
        let mut gb = [0u8; 16];
        let mut dst = ui::Buf::new();
        dst.s(ip_str(e.dest, &mut db)).s("/").num(e.prefix as u32);
        w.text(ui::px(24), ui::px(ry), ui::text(), dst.str());
        if e.gateway == 0 {
            w.text(ui::px(170), ui::px(ry), ui::text(), "直连");
        } else {
            w.text(ui::px(170), ui::px(ry), ui::text(), ip_str(e.gateway, &mut gb));
        }
        let iface = e.iface_str();
        w.text(ui::px(294), ui::px(ry), ui::dim(), if iface.is_empty() { "—" } else { iface });
        let mut mb = ui::Buf::new();
        mb.num(e.metric);
        w.text(ui::px(366), ui::px(ry), ui::dim(), mb.str());
        let kind = if (e.flags & sinfo::ROUTE_FLAG_DEFAULT) != 0 {
            "默认"
        } else if (e.flags & sinfo::ROUTE_FLAG_CONNECTED) != 0 {
            "直连"
        } else {
            "静态"
        };
        w.text(ui::px(426), ui::px(ry), ui::text(), kind);
    }

    w.text(ui::px(24), ui::px(276), ui::accent(), "路由缓存（30 秒有效）");
    w.text(ui::px(24), ui::px(298), ui::dim(), "目标地址");
    w.text(ui::px(150), ui::px(298), ui::dim(), "下一跳");
    w.text(ui::px(286), ui::px(298), ui::dim(), "命中");
    w.text(ui::px(344), ui::px(298), ui::dim(), "年龄");
    w.text(ui::px(430), ui::px(298), ui::dim(), "接口");
    w.shape(wm::OP_HLINE, ui::px(14), ui::px(315), ui::cw() - ui::px(28), 1, ui::line());

    if d.rcache_n == 0 {
        w.text(ui::px(24), ui::px(338), ui::dim(), "路由缓存为空（发送流量或点击刷新路由缓存后生成）");
    }
    for i in 0..d.rcache_n {
        let Some(e) = d.rcache[i] else { continue };
        let ry = 320 + (i as i16) * 21;
        let mut db = [0u8; 16];
        let mut gb = [0u8; 16];
        w.text(ui::px(24), ui::px(ry), ui::text(), ip_str(e.dest, &mut db));
        if e.gateway == 0 {
            w.text(ui::px(150), ui::px(ry), ui::text(), "直连");
        } else {
            w.text(ui::px(150), ui::px(ry), ui::text(), ip_str(e.gateway, &mut gb));
        }
        let mut hb = ui::Buf::new();
        hb.num(e.hits);
        w.text(ui::px(286), ui::px(ry), ui::dim(), hb.str());
        let mut ab = ui::Buf::new();
        fmt_secs(&mut ab, e.age_ms);
        w.text(ui::px(344), ui::px(ry), ui::dim(), ab.str());
        let iface = e.iface_str();
        w.text(ui::px(430), ui::px(ry), ui::dim(), if iface.is_empty() { "—" } else { iface });
    }

    button(w, 24, 110, "刷新列表");
    button(w, 142, 150, "刷新路由缓存");
    button(w, 300, 150, "清空 ARP 缓存");
    w.text(ui::px(24), ui::px(NOTE_Y), ui::dim(),
           if note.is_empty() { "F5 刷新 · 刷新路由缓存会清除全部下一跳缓存" } else { note });
    menu.draw(w);
    w.invalidate();
}

fn draw(w: &mut wm::Win, tab: u8, n: &sinfo::Net, d: &DiagData,
        note: &str, menu: &ui::Menu) {
    w.clear();
    w.fill(0, ui::px(0), ui::cw(), ui::ch(), ui::bg());
    w.fill(0, ui::px(0), ui::cw(), ui::px(28), ui::card_bg());
    w.shape(wm::OP_HLINE, 0, ui::px(28), ui::cw(), 1, ui::line());
    w.text(ui::px(12), ui::px(9), ui::text(), "网络");
    draw_tabs(w, tab);
    match tab {
        TAB_ARP => draw_arp(w, d, note, menu),
        TAB_ROUTE => draw_route(w, d, note, menu),
        _ => draw_status(w, n, note, menu),
    }
}

/* Right-click menu: test actions remain reachable from every tab, and the
 * diagnostics actions do not require finding the bottom buttons. */
fn netman_menu(menu: &mut ui::Menu, x: i32, y: i32, cw: i16, ch: i16) {
    menu.set(&[
        ui::MenuItem::new("状态页", 1, 0),
        ui::MenuItem::new("ARP 表", 2, 0),
        ui::MenuItem::new("路由表", 3, 0),
        ui::MenuItem::new("", 0, ui::MENU_SEPARATOR),
        ui::MenuItem::new("刷新列表", 4, 0),
        ui::MenuItem::new("刷新路由缓存", 5, 0),
        ui::MenuItem::new("清空 ARP 缓存", 6, 0),
        ui::MenuItem::new("", 0, ui::MENU_SEPARATOR),
        ui::MenuItem::new("Ping 网关", 10, 0),
        ui::MenuItem::new("TCP 回显测试", 11, 0),
        ui::MenuItem::new("NCSI 检测", 12, 0),
    ]);
    menu.open(x, y, cw, ch);
}

fn do_action(action: u16, sys_port: u64, tab: &mut u8, n: &mut sinfo::Net,
             d: &mut DiagData, note: &mut ui::Buf, menu: &mut ui::Menu) {
    match action {
        1 => {
            *tab = TAB_STATUS;
            *note = ui::Buf::new();
        }
        2 => {
            *tab = TAB_ARP;
            refresh_diag(sys_port, d);
            *note = ui::Buf::new();
        }
        3 => {
            *tab = TAB_ROUTE;
            refresh_diag(sys_port, d);
            *note = ui::Buf::new();
        }
        4 => {
            *n = sinfo::net(sys_port).unwrap_or(*n);
            refresh_diag(sys_port, d);
            let mut nb = ui::Buf::new();
            nb.s("状态与缓存列表已刷新");
            *note = nb;
        }
        5 => {
            let mut nb = ui::Buf::new();
            match sinfo::netdiag_flush_route(sys_port) {
                Some(r) if r.status == sinfo::NETDIAG_STATUS_OK => {
                    nb.s("路由缓存已刷新，清除 ").num(r.total as u32).s(" 条");
                }
                _ => {
                    nb.s("刷新路由缓存失败");
                }
            }
            *note = nb;
            refresh_diag(sys_port, d);
        }
        6 => {
            let mut nb = ui::Buf::new();
            match sinfo::netdiag_flush_arp(sys_port) {
                Some(r) if r.status == sinfo::NETDIAG_STATUS_OK => {
                    nb.s("已清空 ").num(r.total as u32).s(" 条 ARP 缓存");
                }
                _ => {
                    nb.s("清空 ARP 缓存失败");
                }
            }
            *note = nb;
            refresh_diag(sys_port, d);
        }
        10 => {
            let mut nb = ui::Buf::new();
            nb.s(ping_gateway(sys_port, n.gw));
            *note = nb;
            *n = sinfo::net(sys_port).unwrap_or(*n);
        }
        11 => {
            let gw = n.gw;
            let _ = sinfo::tcp_test(sys_port, gw, 9000);
            let mut nb = ui::Buf::new();
            nb.s("连接 10.0.2.2:9000");
            *note = nb;
            *n = sinfo::net(sys_port).unwrap_or(*n);
        }
        12 => {
            let _ = sinfo::ncsi(sys_port);
            let mut nb = ui::Buf::new();
            nb.s("NCSI 检测中…");
            *note = nb;
            *n = sinfo::net(sys_port).unwrap_or(*n);
        }
        _ => {}
    }
    menu.close();
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] netman up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else {
        sys::exit(1);
    };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else {
        sys::exit(2);
    };
    let (wx, wy, cw, ch) = ui::window_size(sys_port, W, H);
    let Some(mut win) = wm::Win::create(wm_port, wx as i32, wy as i32,
                                        cw as i32 + 2,
                                        ch as i32 + wm::FRAME_H, "网络")
    else {
        sys::exit(3);
    };

    ui::init(sys_port);
    ui::set_layout(cw, ch, W, H);
    let mut tab = TAB_STATUS;
    let mut note = ui::Buf::new();
    let mut n = sinfo::net(sys_port).unwrap_or(sinfo::Net {
        ndev: 0, dhcp: 0, ping_state: 0, tcp_state: 0,
        ip: 0, mask: 0, gw: 0, rtt_ms: 0, tcp_bytes: 0,
        rx_pkts: 0, tx_pkts: 0, rx_err: 0, tx_err: 0,
        link: 0, state: 0, mac: [0; 6], speed_mbps: 0, pad: 0,
        ncsi: 0, ncsi_pad: 0, http_code: 0, ncsi_ms: 0,
        model: [0; 32],
    });
    let mut d = DiagData::new();
    refresh_diag(sys_port, &mut d);

    let mut menu = ui::Menu::new();
    draw(&mut win, tab, &n, &d, note.str(), &menu);

    let mut idle = 0u32;
    loop {
        while let Some(ev) = win.next_event() {
            match ev {
                wm::Ev::Close => {
                    win.destroy();
                    sys::exit(0);
                }
                wm::Ev::Key(k, _) => {
                    if k == b'1' as u32 {
                        tab = TAB_STATUS;
                        note = ui::Buf::new();
                        draw(&mut win, tab, &n, &d, note.str(), &menu);
                    } else if k == b'2' as u32 {
                        tab = TAB_ARP;
                        refresh_diag(sys_port, &mut d);
                        note = ui::Buf::new();
                        draw(&mut win, tab, &n, &d, note.str(), &menu);
                    } else if k == b'3' as u32 {
                        tab = TAB_ROUTE;
                        refresh_diag(sys_port, &mut d);
                        note = ui::Buf::new();
                        draw(&mut win, tab, &n, &d, note.str(), &menu);
                    } else if k == wm::KEY_F5 {
                        n = sinfo::net(sys_port).unwrap_or(n);
                        refresh_diag(sys_port, &mut d);
                        let mut nb = ui::Buf::new();
                        nb.s("已刷新");
                        note = nb;
                        draw(&mut win, tab, &n, &d, note.str(), &menu);
                    } else if k == wm::KEY_ESC && menu.is_open() {
                        menu.close();
                        draw(&mut win, tab, &n, &d, note.str(), &menu);
                    }
                }
                wm::Ev::Mouse(m)
                    if menu.is_open() && m.kind == wm::MOUSE_MOVE =>
                {
                    menu.motion(m.x, m.y);
                    draw(&mut win, tab, &n, &d, note.str(), &menu);
                }
                wm::Ev::Mouse(m)
                    if menu.is_open()
                        && m.kind == wm::MOUSE_DOWN
                        && m.button == wm::BUTTON_RIGHT =>
                {
                    netman_menu(&mut menu, m.x, m.y, ui::cw(), ui::ch());
                    draw(&mut win, tab, &n, &d, note.str(), &menu);
                }
                wm::Ev::Mouse(m)
                    if menu.is_open()
                        && m.kind == wm::MOUSE_DOWN
                        && m.button == wm::BUTTON_LEFT =>
                {
                    if let Some(action) = menu.click(m.x, m.y) {
                        do_action(action, sys_port, &mut tab, &mut n, &mut d, &mut note, &mut menu);
                    } else {
                        menu.close();
                    }
                    draw(&mut win, tab, &n, &d, note.str(), &menu);
                }
                wm::Ev::Mouse(m)
                    if m.kind == wm::MOUSE_DOWN && m.button == wm::BUTTON_RIGHT =>
                {
                    netman_menu(&mut menu, m.x, m.y, ui::cw(), ui::ch());
                    draw(&mut win, tab, &n, &d, note.str(), &menu);
                }
                wm::Ev::Mouse(m)
                    if m.kind == wm::MOUSE_DOWN && m.button == wm::BUTTON_LEFT =>
                {
                    let mut changed = false;
                    for i in 0..3u8 {
                        let x = 12 + TAB_STEP * i as i16;
                        if in_rect(m.x, m.y, x, TAB_Y, TAB_W, TAB_H) {
                            tab = i;
                            note = ui::Buf::new();
                            if tab != TAB_STATUS {
                                refresh_diag(sys_port, &mut d);
                            }
                            changed = true;
                            break;
                        }
                    }
                    if !changed && in_rect(m.x, m.y, 0, BTN_Y, W, BTN_H) {
                        if tab == TAB_STATUS {
                            if in_rect(m.x, m.y, 24, BTN_Y, 110, BTN_H) {
                                do_action(10, sys_port, &mut tab, &mut n, &mut d, &mut note, &mut menu);
                            } else if in_rect(m.x, m.y, 146, BTN_Y, 130, BTN_H) {
                                do_action(11, sys_port, &mut tab, &mut n, &mut d, &mut note, &mut menu);
                            } else if in_rect(m.x, m.y, 288, BTN_Y, 110, BTN_H) {
                                do_action(12, sys_port, &mut tab, &mut n, &mut d, &mut note, &mut menu);
                            }
                        } else {
                            if in_rect(m.x, m.y, 24, BTN_Y, 110, BTN_H) {
                                do_action(4, sys_port, &mut tab, &mut n, &mut d, &mut note, &mut menu);
                            } else if in_rect(m.x, m.y, 136, BTN_Y, 164, BTN_H) {
                                do_action(5, sys_port, &mut tab, &mut n, &mut d, &mut note, &mut menu);
                            } else if in_rect(m.x, m.y, 300, BTN_Y, 150, BTN_H) {
                                do_action(6, sys_port, &mut tab, &mut n, &mut d, &mut note, &mut menu);
                            }
                        }
                        changed = true;
                    }
                    if changed {
                        draw(&mut win, tab, &n, &d, note.str(), &menu);
                    }
                }
                wm::Ev::Resize(w, h) => {
                    if ui::adopt_client_size(w as i16, h as i16) {
                        draw(&mut win, tab, &n, &d, note.str(), &menu);
                    }
                }
                _ => {}
            }
        }
        idle += 1;
        if ui::poll(sys_port) {
            draw(&mut win, tab, &n, &d, note.str(), &menu);
        }
        if idle >= 40 {
            idle = 0;
            n = sinfo::net(sys_port).unwrap_or(n);
            if tab != TAB_STATUS {
                refresh_diag(sys_port, &mut d);
            }
            draw(&mut win, tab, &n, &d, note.str(), &menu);
        }
        sys::sleep_ticks(1);
    }
}
