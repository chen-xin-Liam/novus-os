//! Novus OS - network panel (M10).
//!
//! Shows what the kernel actually has: link type (Ethernet / fiber /
//! wireless), the DHCP lease, counters, and three live tests - ICMP echo, a
//! TCP round trip, and the NCSI probe that fetches connecttest.txt - that run
//! inside the kernel and report through sysinfo.

#![no_std]
#![no_main]

use novus_apps::{ipc, sinfo, sys, ui, wm};

const TEST_BUTTON_Y: i16 = 470;

/// The test row is drawn and clicked in the same space; keep the two in step.
fn btn_y() -> i16 { ui::px(TEST_BUTTON_Y) }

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

/// Rows are authored against a 520x524 draft; both the card box and the text
/// inside it have to travel through the same scale, or the rows drift out of
/// the cards and the last card loses its content.
fn card(w: &mut wm::Win, y: i16, h: i16, title: &str) {
    /* The fill is the theme card, not a frozen near-white. Against the dark
     * palette every label on this card is drawn in ui::text(), so a hard
     * coded 0xFAFAFC put white text on a white card and the whole panel
     * went blank whenever the user picked the dark theme. */
    w.fill(ui::px(10), ui::px(y), ui::cw() - ui::px(20), ui::px(h), ui::card_bg());
    w.frame(ui::px(10), ui::px(y), ui::cw() - ui::px(20), ui::px(h), ui::line());
    w.text(ui::px(24), ui::px(y) + ui::px(10), ui::text(), title);
}

fn kv(w: &mut wm::Win, y: i16, key: &str, value: &str) {
    w.text(ui::px(24), ui::px(y), ui::dim(), key);
    w.text(ui::px(110), ui::px(y), ui::text(), value);
}

fn draw(w: &mut wm::Win, n: &sinfo::Net, note: &str, menu: &ui::Menu) {
    let mut b = [0u8; 16];
    let mut m = [0u8; 16];
    let mut g = [0u8; 16];

    w.clear();
    w.fill(0, ui::px(0), ui::cw(), ui::ch(), ui::bg());
    w.fill(0, ui::px(0), ui::cw(), ui::px(28), ui::card_bg());
    w.shape(wm::OP_HLINE, 0, ui::px(28), ui::cw(), 1, ui::line());
    w.text(ui::px(12), ui::px(9), ui::text(), "网络");

    card(w, 40, 140, "链路");
    kv(w, 70, "类型", link_name(n.link));
    kv(w, 92, "型号", if n.model().is_empty() { "—" } else { n.model() });
    kv(w, 114, "状态", state_name(n.state));
    kv(w, 136, "速率", if n.speed_mbps >= 1000 { "1 Gbps" } else { "100 Mbps" });
    {
        let mut line = ui::Buf::new();

        line.num(n.ndev as u32);
        kv(w, 158, "设备数", line.str());
    }

    card(w, 188, 112, "地址");
    kv(w, 218, "IP", ip_str(n.ip, &mut b));
    kv(w, 240, "掩码", ip_str(n.mask, &mut m));
    kv(w, 262, "网关", ip_str(n.gw, &mut g));
    kv(w, 284, "DHCP", match n.dhcp {
        2 => "已获取租约",
        1 => "获取中…",
        3 => "超时（静态地址）",
        _ => "未启动",
    });

    card(w, 306, 80, "计数与测试");
    {
        let mut line = ui::Buf::new();

        line.s("收 ").num(n.rx_pkts as u32).s("  发 ").num(n.tx_pkts as u32)
            .s("  错 ").num((n.rx_err + n.tx_err) as u32);
        w.text(ui::px(24), ui::px(336), ui::dim(), line.str());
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
        w.text(ui::px(24), ui::px(356), ui::dim(), line.str());
    }

    card(w, 394, 68, "联网检测");
    kv(w, 424, "结果", ncsi_name(n.ncsi));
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
        w.text(ui::px(24), ui::px(444), ui::dim(), line.str());
    }

    /* Buttons. */
    w.fill(ui::px(24), btn_y(), ui::px(110), ui::px(26), ui::row_sel());
    w.frame(ui::px(24), btn_y(), ui::px(110), ui::px(26), ui::accent());
    w.text(ui::px(34), btn_y() + ui::px(6), ui::text(), "Ping 网关");

    w.fill(ui::px(146), btn_y(), ui::px(130), ui::px(26), ui::row_sel());
    w.frame(ui::px(146), btn_y(), ui::px(130), ui::px(26), ui::accent());
    w.text(ui::px(156), btn_y() + ui::px(6), ui::text(), "TCP 回显测试");

    w.fill(ui::px(288), btn_y(), ui::px(110), ui::px(26), ui::row_sel());
    w.frame(ui::px(288), btn_y(), ui::px(110), ui::px(26), ui::accent());
    w.text(ui::px(298), btn_y() + ui::px(6), ui::text(), "NCSI 检测");

    w.text(ui::px(24), btn_y() + ui::px(34), ui::dim(), if note.is_empty() { "ncsi.novus-os.ryzn.pro" } else { note });
    menu.draw(w);
    w.invalidate();
}

/* Network state and test requests go through the named sysinfo IPC service;
 * the app has no direct device handle and only renders the kernel's snapshot.
 * A missing service is a startup error rather than a fabricated live state. */
fn netman_menu(menu: &mut ui::Menu, x: i32, y: i32, cw: i16, ch: i16) {
    menu.set(&[
        ui::MenuItem::new("Ping 网关", 1, 0),
        ui::MenuItem::new("TCP 回显测试", 2, 0),
        ui::MenuItem::new("NCSI 检测", 3, 0),
        ui::MenuItem::new("", 0, ui::MENU_SEPARATOR),
        ui::MenuItem::new("刷新状态", 4, 0),
    ]);
    menu.open(x, y, cw, ch);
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
    let (wx, wy, cw, ch) = ui::window_size(sys_port, 520, 524);
    let Some(mut win) = wm::Win::create(wm_port, wx as i32, wy as i32,
                                        cw as i32 + 2,
                                        ch as i32 + wm::FRAME_H, "网络")
    else {
        sys::exit(3);
    };

    ui::init(sys_port);
    ui::set_layout(cw, ch, 520, 524);
    let mut note: &str = "";
    let mut n = sinfo::net(sys_port).unwrap_or(sinfo::Net {
        ndev: 0, dhcp: 0, ping_state: 0, tcp_state: 0,
        ip: 0, mask: 0, gw: 0, rtt_ms: 0, tcp_bytes: 0,
        rx_pkts: 0, tx_pkts: 0, rx_err: 0, tx_err: 0,
        link: 0, state: 0, mac: [0; 6], speed_mbps: 0, pad: 0,
        ncsi: 0, ncsi_pad: 0, http_code: 0, ncsi_ms: 0,
        model: [0; 32],
    });

    let mut menu = ui::Menu::new();
    draw(&mut win, &n, note, &menu);

    /* Test buttons enqueue work, then later snapshots reveal its completion.
     * Periodic refresh keeps counters and asynchronous results current without
     * blocking the window's event loop on a network operation. */
    let mut idle = 0u32;
    loop {
        while let Some(ev) = win.next_event() {
            match ev {
                wm::Ev::Close => {
                    win.destroy();
                    sys::exit(0);
                }
                wm::Ev::Mouse(m)
                    if menu.is_open() && m.kind == wm::MOUSE_MOVE =>
                {
                    menu.motion(m.x, m.y);
                    draw(&mut win, &n, note, &menu);
                }
                wm::Ev::Mouse(m)
                    if menu.is_open()
                        && m.kind == wm::MOUSE_DOWN
                        && m.button == wm::BUTTON_RIGHT =>
                {
                    netman_menu(&mut menu, m.x, m.y, ui::cw(), ui::ch());
                    draw(&mut win, &n, note, &menu);
                }
                wm::Ev::Mouse(m)
                    if menu.is_open()
                        && m.kind == wm::MOUSE_DOWN
                        && m.button == wm::BUTTON_LEFT =>
                {
                    if let Some(action) = menu.click(m.x, m.y) {
                        match action {
                            1 => note = ping_gateway(sys_port, n.gw),
                            2 => { let gw = n.gw; let _ = sinfo::tcp_test(sys_port, gw, 9000); note = "连接 10.0.2.2:9000"; }
                            3 => { let _ = sinfo::ncsi(sys_port); note = "NCSI 检测中…"; }
                            4 => note = "状态已刷新",
                            _ => {}
                        }
                        n = sinfo::net(sys_port).unwrap_or(n);
                    } else {
                        menu.close();
                    }
                    draw(&mut win, &n, note, &menu);
                }
                wm::Ev::Mouse(m)
                    if m.kind == wm::MOUSE_DOWN && m.button == wm::BUTTON_RIGHT =>
                {
                    netman_menu(&mut menu, m.x, m.y, ui::cw(), ui::ch());
                    draw(&mut win, &n, note, &menu);
                }
                wm::Ev::Key(k, _) if k == wm::KEY_ESC && menu.is_open() => {
                    menu.close();
                    draw(&mut win, &n, note, &menu);
                }
                wm::Ev::Mouse(m)
                    if !menu.is_open()
                        && m.kind == wm::MOUSE_DOWN
                        && m.button == wm::BUTTON_LEFT =>
                {
                    let by0 = btn_y() as i32;
                    let by1 = (btn_y() + ui::px(26)) as i32;
                    let bx0 = ui::px(24) as i32;
                    let bx1 = bx0 + ui::px(110) as i32;
                    let tx0 = ui::px(146) as i32;
                    let tx1 = tx0 + ui::px(130) as i32;
                    let nx0 = ui::px(288) as i32;
                    let nx1 = nx0 + ui::px(110) as i32;

                    if m.x >= bx0 && m.x < bx1 && m.y >= by0 && m.y < by1 {
                        note = ping_gateway(sys_port, n.gw);
                    } else if m.x >= tx0 && m.x < tx1 && m.y >= by0 && m.y < by1 {
                        let gw = n.gw;
                        let _ = sinfo::tcp_test(sys_port, gw, 9000);
                        note = "连接 10.0.2.2:9000";
                    } else if m.x >= nx0 && m.x < nx1 && m.y >= by0 && m.y < by1 {
                        let _ = sinfo::ncsi(sys_port);
                        note = "NCSI 检测中…";
                    }
                    n = sinfo::net(sys_port).unwrap_or(n);
                    draw(&mut win, &n, note, &menu);
                }
                wm::Ev::Resize(w, h) => {
                    if ui::adopt_client_size(w as i16, h as i16) {
                        draw(&mut win, &n, note, &menu);
                    }
                }
                _ => {}
            }
        }
        idle += 1;
        if ui::poll(sys_port) {
            draw(&mut win, &n, note, &menu);
        }
        if idle >= 40 {
            idle = 0;
            n = sinfo::net(sys_port).unwrap_or(n);
            draw(&mut win, &n, note, &menu);
        }
        /* B-39: the 0.4 s refresh cadence above only means 0.4 s if this
         * loop actually blocks; with yield_now() `idle >= 40` was hit in
         * microseconds. */
        sys::sleep_ticks(1);
    }
}
