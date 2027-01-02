//! Novus OS - 系统信息详情页。
//!
//! 通过 sysinfo 0x0337/0x0338 分六页读取真实硬件与系统信息：CPU（CPUID +
//! 引导阶段共享内存）、主板/整机（SMBIOS Type 1/2）、显卡（GPU 探测 +
//! PCI/显示输出）、内存（PMM 实时计数 + SMBIOS Type 17）、固件（SMBIOS
//! Type 0 + ACPI FADT + 引导接口）与系统版本（版本头/内核版本/构建号）。
//! 默认概览页同时显示六类摘要，点击左侧导航或概览行查看详情。

#![no_std]
#![no_main]

use novus_apps::{ipc, sinfo, sys, ui, wm};

const CW: i16 = 720;
const CH: i16 = 480;
const NAV: usize = 7;

#[derive(Clone, Copy)]
struct InfoState {
    cpu: Option<sinfo::SysDetailCpu>,
    board: Option<sinfo::SysDetailBoard>,
    gpu: Option<sinfo::SysDetailGpu>,
    mem: Option<sinfo::SysDetailMem>,
    fw: Option<sinfo::SysDetailFw>,
    os: Option<sinfo::SysDetailOs>,
    comps: u32,
}

fn page_data<T: Copy>(port: u64, page: u32) -> Option<T> {
    let r = sinfo::sysdetail(port, page)?;
    if r.status != 0 {
        return None;
    }
    r.data_as::<T>()
}

fn count_components(port: u64) -> u32 {
    let mut n = 0u32;
    while n < 64 {
        match sinfo::component(port, n) {
            Some(c) => {
                if c.id_str().is_empty() {
                    break;
                }
                n += 1;
            }
            None => break,
        }
    }
    n
}

fn reload(port: u64) -> InfoState {
    InfoState {
        cpu: page_data(port, sinfo::SYSDETAIL_PAGE_CPU),
        board: page_data(port, sinfo::SYSDETAIL_PAGE_BOARD),
        gpu: page_data(port, sinfo::SYSDETAIL_PAGE_GPU),
        mem: page_data(port, sinfo::SYSDETAIL_PAGE_MEMORY),
        fw: page_data(port, sinfo::SYSDETAIL_PAGE_FIRMWARE),
        os: page_data(port, sinfo::SYSDETAIL_PAGE_OS),
        comps: count_components(port),
    }
}

fn nav_label(i: usize) -> &'static str {
    match i {
        0 => ui::l("概览", "Overview"),
        1 => "CPU",
        2 => ui::l("主板", "Motherboard"),
        3 => ui::l("显卡", "Graphics"),
        4 => ui::l("内存", "Memory"),
        5 => ui::l("固件", "Firmware"),
        _ => ui::l("系统版本", "OS Version"),
    }
}

fn nav_rect(i: usize) -> (i16, i16, i16, i16) {
    (22, 92 + i as i16 * 44, 152, 36)
}

fn arch_name() -> &'static str {
    #[cfg(target_arch = "x86_64")]
    {
        "x86_64"
    }
    #[cfg(target_arch = "aarch64")]
    {
        "aarch64"
    }
    #[cfg(not(any(target_arch = "x86_64", target_arch = "aarch64")))]
    {
        "unknown"
    }
}

fn cstr(bytes: &[u8]) -> &str {
    let mut end = bytes.len();
    while end > 0 && bytes[end - 1] == 0 {
        end -= 1;
    }
    while end > 0 && (bytes[end - 1] == b' ' || bytes[end - 1] == b'\t') {
        end -= 1;
    }
    let mut start = 0usize;
    while start < end && (bytes[start] == b' ' || bytes[start] == b'\t') {
        start += 1;
    }
    core::str::from_utf8(&bytes[start..end]).unwrap_or("")
}

fn or_unknown<'a>(s: &'a str, unknown: &'a str) -> &'a str {
    if s.is_empty() { unknown } else { s }
}

fn join2(b: &mut ui::Buf, a: &str, c: &str) {
    if !a.is_empty() {
        b.s(a);
    }
    if !c.is_empty() {
        if !a.is_empty() {
            b.s(" ");
        }
        b.s(c);
    }
}

fn fmt_kb(b: &mut ui::Buf, kb: u64) {
    let mib = kb / 1024;
    if mib >= 1024 {
        let gib = mib / 1024;
        let frac = (mib % 1024) * 100 / 1024;
        b.num(gib as u32).s(".");
        if frac < 10 {
            b.s("0");
        }
        b.num(frac as u32).s(" GiB");
    } else {
        b.num(mib as u32).s(" MiB");
    }
}

fn fmt_bytes(b: &mut ui::Buf, bytes: u64) {
    fmt_kb(b, bytes / 1024);
}

fn fmt_mhz(b: &mut ui::Buf, mhz: u32) {
    if mhz == 0 {
        b.s("--");
        return;
    }
    if mhz >= 1000 {
        let frac = (mhz % 1000) / 10;
        b.num(mhz / 1000).s(".");
        if frac < 10 {
            b.s("0");
        }
        b.num(frac).s(" GHz");
    } else {
        b.num(mhz).s(" MHz");
    }
}

fn fmt_refresh(b: &mut ui::Buf, mhz: u32) {
    if mhz == 0 {
        b.s("--");
        return;
    }
    let frac = (mhz % 1000) / 10;
    b.num(mhz / 1000);
    if frac != 0 {
        b.s(".");
        if frac < 10 {
            b.s("0");
        }
        b.num(frac);
    }
    b.s(" Hz");
}

fn hex4(b: &mut ui::Buf, v: u16) {
    let digits = b"0123456789ABCDEF";
    let mut shift = 12u32;
    loop {
        let c = [digits[((v >> shift) & 0xF) as usize]];
        b.s(core::str::from_utf8(&c).unwrap_or(""));
        if shift == 0 {
            break;
        }
        shift -= 4;
    }
}

fn mem_type_name(t: u8) -> Option<&'static str> {
    match t {
        0x03 => Some("DRAM"),
        0x0F => Some("SDRAM"),
        0x12 => Some("DDR"),
        0x13 => Some("DDR2"),
        0x14 => Some("DDR2 FB-DIMM"),
        0x18 => Some("DDR3"),
        0x1A => Some("DDR4"),
        0x1B => Some("LPDDR"),
        0x1C => Some("LPDDR2"),
        0x1D => Some("LPDDR3"),
        0x1E => Some("LPDDR4"),
        0x20 => Some("HBM"),
        0x21 => Some("HBM2"),
        0x22 => Some("DDR5"),
        0x23 => Some("LPDDR5"),
        0x24 => Some("HBM3"),
        _ => None,
    }
}

fn source_name(src: u8) -> Option<&'static str> {
    match src {
        1 => Some(ui::l("传统 BIOS 入口", "Legacy BIOS entry")),
        2 => Some(ui::l("SMBIOS 3 入口", "SMBIOS 3 entry")),
        3 => Some(ui::l("UEFI 配置表", "UEFI config table")),
        _ => None,
    }
}

fn overview_geom(h: i16) -> (i16, i16) {
    let top: i16 = 80;
    let card_h = ((h - 42) - top).max(200);
    let rowh = ((card_h - 56) / 6).clamp(34, 58);
    (rowh, top + 56)
}

fn detail_geom(h: i16) -> (i16, i16) {
    let top: i16 = 80;
    let card_h = ((h - 42) - top).max(200);
    let rowh = ((card_h - 56) / 8).clamp(26, 44);
    (rowh, top + 50)
}

fn draw_overview(win: &mut wm::Win, st: &InfoState, x0: i16, maxw: i16) {
    let rowh;
    let mut y;
    {
        let (r, y0) = overview_geom(ui::ch());
        rowh = r;
        y = y0;
    }
    for i in 0..6usize {
        win.text(x0, y, ui::dim(), nav_label(i + 1));
        let v = overview_value(i, st);
        win.text(x0 + 110, y, ui::text(), ui::fit(v.str(), maxw));
        y += rowh;
    }
}

fn overview_value(i: usize, st: &InfoState) -> ui::Buf {
    let unknown = ui::l("未知", "Unknown");
    let mut b = ui::Buf::new();
    match i {
        0 => {
            if let Some(c) = st.cpu {
                let brand = cstr(&c.brand);
                let vendor = cstr(&c.vendor);
                b.s(or_unknown(if brand.is_empty() { vendor } else { brand }, unknown));
                if c.logical_cpus != 0 {
                    b.s(" · ").num(c.logical_cpus).s(ui::l(" 核", " cores"));
                }
            } else {
                b.s(unknown);
            }
        }
        1 => {
            if let Some(bd) = st.board {
                let bv = cstr(&bd.board_vendor);
                let bp = cstr(&bd.board_product);
                if bv.is_empty() && bp.is_empty() {
                    join2(&mut b, cstr(&bd.system_vendor), cstr(&bd.system_product));
                } else {
                    join2(&mut b, bv, bp);
                }
                if b.str().is_empty() {
                    b.s(unknown);
                }
            } else {
                b.s(unknown);
            }
        }
        2 => {
            if let Some(g) = st.gpu {
                let name = cstr(&g.name);
                let vendor = cstr(&g.vendor);
                if g.flags & sinfo::SYSDETAIL_GPU_F_PRESENT != 0 {
                    b.s(or_unknown(if name.is_empty() { vendor } else { name }, unknown));
                } else {
                    b.s(unknown);
                }
            } else {
                b.s(unknown);
            }
        }
        3 => {
            if let Some(m) = st.mem {
                if m.total_kb != 0 {
                    fmt_kb(&mut b, m.total_kb);
                } else {
                    b.s(unknown);
                }
            } else {
                b.s(unknown);
            }
        }
        4 => {
            if let Some(f) = st.fw {
                if f.flags & sinfo::SYSDETAIL_FW_F_BIOS != 0 {
                    join2(&mut b, cstr(&f.bios_vendor), cstr(&f.bios_version));
                } else if f.flags & sinfo::SYSDETAIL_FW_F_ACPI != 0 {
                    b.s(cstr(&f.acpi_oem));
                }
                if b.str().is_empty() {
                    b.s(unknown);
                }
            } else {
                b.s(unknown);
            }
        }
        _ => {
            if let Some(o) = st.os {
                let product = cstr(&o.product);
                let version = cstr(&o.version);
                let arch = cstr(&o.arch);
                b.s(or_unknown(product, "Novus OS"));
                b.s(" ").s(or_unknown(version, env!("NOVUS_VERSION")));
                b.s(" · ").s(or_unknown(arch, arch_name()));
            } else {
                b.s("Novus OS ").s(env!("NOVUS_VERSION")).s(" · ").s(arch_name());
            }
        }
    }
    b
}

fn detail_row(win: &mut wm::Win, x0: i16, y: i16, maxw: i16, label: &str, value: &str) {
    win.text(x0, y, ui::dim(), label);
    win.text(x0 + 128, y, ui::text(), ui::fit(value, maxw));
}

fn val_or_unknown<'a>(v: &'a ui::Buf, unknown: &'a str) -> &'a str {
    if v.str().is_empty() { unknown } else { v.str() }
}

fn draw_cpu(win: &mut wm::Win, st: &InfoState, x0: i16, top: i16, rowh: i16, maxw: i16) {
    let unknown = ui::l("未知", "Unknown");
    let mut y = top + 50;
    let c = st.cpu;
    let (brand, vendor) = if let Some(ref c) = st.cpu {
        (cstr(&c.brand), cstr(&c.vendor))
    } else {
        ("", "")
    };
    detail_row(win, x0, y, maxw, ui::l("处理器型号", "Processor"), or_unknown(brand, unknown));
    y += rowh;
    detail_row(win, x0, y, maxw, ui::l("厂商", "Vendor"), or_unknown(vendor, unknown));
    y += rowh;
    let mut b = ui::Buf::new();
    if let Some(c) = c {
        b.num(c.logical_cpus).s(" (");
        b.s(ui::l("在线 ", "online ")).num(c.online_cpus).s(")");
    }
    detail_row(win, x0, y, maxw, ui::l("逻辑处理器", "Logical CPUs"),
               val_or_unknown(&b, unknown));
    y += rowh;
    let mut b = ui::Buf::new();
    if let Some(c) = c {
        if c.flags & sinfo::SYSDETAIL_CPU_F_CPUID != 0 {
            let f = c.family_model_stepping;
            b.s(ui::l("家族 ", "Family ")).num((f >> 16) & 0xFF);
            b.s(ui::l(" · 型号 ", " · Model ")).num((f >> 8) & 0xFF);
            b.s(ui::l(" · 步进 ", " · Stepping ")).num(f & 0xFF);
        }
    }
    detail_row(win, x0, y, maxw, ui::l("家族 / 型号 / 步进", "Family / Model / Stepping"),
               val_or_unknown(&b, unknown));
    y += rowh;
    let mut b = ui::Buf::new();
    if let Some(c) = c {
        fmt_mhz(&mut b, c.base_mhz);
    }
    detail_row(win, x0, y, maxw, ui::l("基准频率", "Base clock"),
               val_or_unknown(&b, unknown));
    y += rowh;
    let mut b = ui::Buf::new();
    if let Some(c) = c {
        fmt_mhz(&mut b, c.max_mhz);
    }
    detail_row(win, x0, y, maxw, ui::l("最高频率", "Max clock"),
               val_or_unknown(&b, unknown));
    y += rowh;
    detail_row(win, x0, y, maxw, ui::l("指令集架构", "Architecture"), arch_name());
}

fn draw_board(win: &mut wm::Win, st: &InfoState, x0: i16, top: i16, rowh: i16, maxw: i16) {
    let unknown = ui::l("未知", "Unknown");
    let mut y = top + 50;
    let (bv, bp, brev, sv, sp) = if let Some(ref d) = st.board {
        (cstr(&d.board_vendor), cstr(&d.board_product), cstr(&d.board_version),
         cstr(&d.system_vendor), cstr(&d.system_product))
    } else {
        ("", "", "", "", "")
    };
    detail_row(win, x0, y, maxw, ui::l("主板厂商", "Board vendor"), or_unknown(bv, unknown));
    y += rowh;
    detail_row(win, x0, y, maxw, ui::l("主板型号", "Board model"), or_unknown(bp, unknown));
    y += rowh;
    detail_row(win, x0, y, maxw, ui::l("主板版本", "Board revision"), or_unknown(brev, unknown));
    y += rowh;
    detail_row(win, x0, y, maxw, ui::l("整机厂商", "System vendor"), or_unknown(sv, unknown));
    y += rowh;
    detail_row(win, x0, y, maxw, ui::l("整机型号", "System model"), or_unknown(sp, unknown));
}

fn draw_gpu(win: &mut wm::Win, st: &InfoState, x0: i16, top: i16, rowh: i16, maxw: i16) {
    let unknown = ui::l("未知", "Unknown");
    let mut y = top + 50;
    let g = st.gpu;
    let (name, vendor) = if let Some(ref g) = st.gpu {
        (cstr(&g.name), cstr(&g.vendor))
    } else {
        ("", "")
    };
    detail_row(win, x0, y, maxw, ui::l("显卡型号", "Graphics"), or_unknown(name, unknown));
    y += rowh;
    detail_row(win, x0, y, maxw, ui::l("厂商", "Vendor"), or_unknown(vendor, unknown));
    y += rowh;
    let mut b = ui::Buf::new();
    if let Some(g) = g {
        if g.vendor_id != 0 || g.device_id != 0 {
            hex4(&mut b, g.vendor_id);
            b.s(":");
            hex4(&mut b, g.device_id);
        }
    }
    detail_row(win, x0, y, maxw, ui::l("PCI 设备 ID", "PCI device ID"), val_or_unknown(&b, unknown));
    y += rowh;
    let mut b = ui::Buf::new();
    if let Some(g) = g {
        b.num(g.pci_count as u32);
    }
    detail_row(win, x0, y, maxw, ui::l("显示控制器数量", "Controllers"), val_or_unknown(&b, unknown));
    y += rowh;
    let mut b = ui::Buf::new();
    if let Some(g) = g {
        b.num(g.display_count as u32);
    }
    detail_row(win, x0, y, maxw, ui::l("显示输出数量", "Outputs"), val_or_unknown(&b, unknown));
    y += rowh;
    let mut b = ui::Buf::new();
    if let Some(g) = g {
        if g.flags & sinfo::SYSDETAIL_GPU_F_MODE != 0 && g.width != 0 && g.height != 0 {
            b.num(g.width).s(" x ").num(g.height);
        }
    }
    detail_row(win, x0, y, maxw, ui::l("当前分辨率", "Resolution"), val_or_unknown(&b, unknown));
    y += rowh;
    let mut b = ui::Buf::new();
    if let Some(g) = g {
        if g.flags & sinfo::SYSDETAIL_GPU_F_MODE != 0 && g.refresh_mhz != 0 {
            fmt_refresh(&mut b, g.refresh_mhz);
        }
    }
    detail_row(win, x0, y, maxw, ui::l("刷新率", "Refresh rate"), val_or_unknown(&b, unknown));
}

fn draw_mem(win: &mut wm::Win, st: &InfoState, x0: i16, top: i16, rowh: i16, maxw: i16) {
    let unknown = ui::l("未知", "Unknown");
    let m = st.mem;
    let mut y = top + 50;
    let mut b = ui::Buf::new();
    if let Some(m) = m {
        if m.total_kb != 0 {
            fmt_kb(&mut b, m.total_kb);
        }
    }
    detail_row(win, x0, y, maxw, ui::l("内存总量", "Total memory"), val_or_unknown(&b, unknown));
    y += rowh;
    let mut b = ui::Buf::new();
    if let Some(m) = m {
        let used = m.total_kb.saturating_sub(m.free_kb);
        if m.total_kb != 0 {
            fmt_kb(&mut b, used);
        }
    }
    detail_row(win, x0, y, maxw, ui::l("已用内存", "Used memory"), val_or_unknown(&b, unknown));
    y += rowh;
    let mut b = ui::Buf::new();
    if let Some(m) = m {
        fmt_kb(&mut b, m.free_kb);
    }
    detail_row(win, x0, y, maxw, ui::l("可用内存", "Free memory"), val_or_unknown(&b, unknown));
    y += rowh;
    let mut b = ui::Buf::new();
    if let Some(m) = m {
        if m.flags & sinfo::SYSDETAIL_MEM_F_RAM_TOP != 0 && m.ram_top_bytes != 0 {
            fmt_bytes(&mut b, m.ram_top_bytes);
        }
    }
    detail_row(win, x0, y, maxw, ui::l("物理地址上限", "Top of RAM"), val_or_unknown(&b, unknown));
    y += rowh;
    let mut b = ui::Buf::new();
    if let Some(m) = m {
        if m.flags & sinfo::SYSDETAIL_MEM_F_MODULE != 0 {
            if let Some(t) = mem_type_name(m.module_type) {
                b.s(t);
            }
        }
    }
    detail_row(win, x0, y, maxw, ui::l("内存类型", "Memory type"), val_or_unknown(&b, unknown));
    y += rowh;
    let mut b = ui::Buf::new();
    if let Some(m) = m {
        if m.flags & sinfo::SYSDETAIL_MEM_F_MODULE != 0 && m.module_speed_mts != 0 {
            b.num(m.module_speed_mts as u32).s(" MT/s");
        }
    }
    detail_row(win, x0, y, maxw, ui::l("内存频率", "Memory speed"), val_or_unknown(&b, unknown));
    y += rowh;
    let mut b = ui::Buf::new();
    if let Some(m) = m {
        if m.flags & sinfo::SYSDETAIL_MEM_F_MODULE != 0 {
            b.num(m.module_count as u32).s(" / ").num(m.slot_count as u32)
                .s(ui::l(" 插槽 · 单条 ", " slots · ")).num(m.module_size_mb)
                .s(" MiB");
        }
    }
    detail_row(win, x0, y, maxw, ui::l("内存模组", "Memory modules"), val_or_unknown(&b, unknown));
    y += rowh;
    let mut b = ui::Buf::new();
    if let Some(m) = m {
        if m.flags & sinfo::SYSDETAIL_MEM_F_MODULE != 0 {
            join2(&mut b, cstr(&m.module_vendor), cstr(&m.module_part));
        }
    }
    detail_row(win, x0, y, maxw, ui::l("模组厂商 / 部件号", "Module vendor / part"),
               val_or_unknown(&b, unknown));
}

fn draw_fw(win: &mut wm::Win, st: &InfoState, x0: i16, top: i16, rowh: i16, maxw: i16) {
    let unknown = ui::l("未知", "Unknown");
    let f = st.fw;
    let mut y = top + 50;
    let flags = f.map(|f| f.flags).unwrap_or(0);
    detail_row(win, x0, y, maxw, ui::l("固件接口", "Firmware interface"),
               if flags & sinfo::SYSDETAIL_FW_F_UEFI != 0 { "UEFI" } else { unknown });
    y += rowh;
    let bv = if let Some(ref f) = st.fw { cstr(&f.bios_vendor) } else { "" };
    detail_row(win, x0, y, maxw, ui::l("BIOS 厂商", "BIOS vendor"),
               if flags & sinfo::SYSDETAIL_FW_F_BIOS != 0 { or_unknown(bv, unknown) } else { unknown });
    y += rowh;
    let bver = if let Some(ref f) = st.fw { cstr(&f.bios_version) } else { "" };
    detail_row(win, x0, y, maxw, ui::l("BIOS 版本", "BIOS version"),
               if flags & sinfo::SYSDETAIL_FW_F_BIOS != 0 { or_unknown(bver, unknown) } else { unknown });
    y += rowh;
    let bdate = if let Some(ref f) = st.fw { cstr(&f.bios_date) } else { "" };
    detail_row(win, x0, y, maxw, ui::l("BIOS 日期", "BIOS date"),
               if flags & sinfo::SYSDETAIL_FW_F_BIOS != 0 { or_unknown(bdate, unknown) } else { unknown });
    y += rowh;
    let oem = if let Some(ref f) = st.fw { cstr(&f.acpi_oem) } else { "" };
    detail_row(win, x0, y, maxw, ui::l("ACPI OEM", "ACPI OEM"),
               if flags & sinfo::SYSDETAIL_FW_F_ACPI != 0 { or_unknown(oem, unknown) } else { unknown });
    y += rowh;
    let mut b = ui::Buf::new();
    if let Some(f) = f {
        if flags & sinfo::SYSDETAIL_FW_F_ACPI != 0 {
            b.num(f.acpi_rev);
        }
    }
    detail_row(win, x0, y, maxw, ui::l("ACPI OEM 修订", "ACPI OEM revision"),
               val_or_unknown(&b, unknown));
    y += rowh;
    let mut b = ui::Buf::new();
    if let Some(f) = f {
        if flags & sinfo::SYSDETAIL_FW_F_SMBIOS != 0 && (f.smbios_major != 0 || f.smbios_minor != 0) {
            b.num(f.smbios_major as u32).s(".").num(f.smbios_minor as u32);
        }
    }
    detail_row(win, x0, y, maxw, ui::l("SMBIOS 版本", "SMBIOS version"),
               val_or_unknown(&b, unknown));
    y += rowh;
    let mut b = ui::Buf::new();
    if let Some(f) = f {
        if flags & sinfo::SYSDETAIL_FW_F_SMBIOS != 0 {
            if let Some(s) = source_name(f.smbios_source) {
                b.s(s);
            }
        }
    }
    detail_row(win, x0, y, maxw, ui::l("信息来源", "Information source"),
               val_or_unknown(&b, unknown));
}

fn draw_os(win: &mut wm::Win, st: &InfoState, x0: i16, top: i16, rowh: i16, maxw: i16) {
    let unknown = ui::l("未知", "Unknown");
    let o = st.os;
    let mut y = top + 50;
    let product = if let Some(ref o) = st.os { cstr(&o.product) } else { "" };
    detail_row(win, x0, y, maxw, ui::l("产品名称", "Product"),
               or_unknown(product, "Novus OS"));
    y += rowh;
    let version = if let Some(ref o) = st.os { cstr(&o.version) } else { "" };
    detail_row(win, x0, y, maxw, ui::l("系统版本", "OS version"),
               or_unknown(version, env!("NOVUS_VERSION")));
    y += rowh;
    let vname = if let Some(ref o) = st.os { cstr(&o.version_name) } else { "" };
    detail_row(win, x0, y, maxw, ui::l("版本代号", "Version name"),
               or_unknown(vname, env!("NOVUS_VERSION_NAME")));
    y += rowh;
    detail_row(win, x0, y, maxw, ui::l("构建号", "Build ID"), env!("NOVUS_BUILD_ID"));
    y += rowh;
    let arch = if let Some(ref o) = st.os { cstr(&o.arch) } else { "" };
    detail_row(win, x0, y, maxw, ui::l("处理器架构", "Architecture"),
               or_unknown(arch, arch_name()));
    y += rowh;
    let mut b = ui::Buf::new();
    if let Some(o) = o {
        let kname = cstr(&o.kernel_name);
        b.s(or_unknown(kname, "Novus Kernel")).s(" ");
        b.num(o.kernel_version);
    }
    detail_row(win, x0, y, maxw, ui::l("内核版本", "Kernel version"),
               val_or_unknown(&b, unknown));
    y += rowh;
    let mut b = ui::Buf::new();
    b.num(st.comps);
    detail_row(win, x0, y, maxw, ui::l("内核组件数", "Kernel components"), b.str());
}

fn draw(win: &mut wm::Win, accent: u32, sel: usize, st: &InfoState) {
    let w = ui::cw();
    let h = ui::ch();
    let top: i16 = 80;
    let card_h = ((h - 42) - top).max(200);

    win.clear();
    win.fill(0, 0, w, h, ui::bg());
    win.fill(0, 0, w, 68, accent);
    win.text_big(20, 16, ui::on_color(accent), ui::l("系统信息", "System Information"));
    win.text(20, 48, ui::on_color(accent),
             ui::l("CPU · 主板 · 显卡 · 内存 · 固件 · 系统版本",
                   "CPU · Board · GPU · Memory · Firmware · OS Version"));

    ui::card(win, 16, top, 164, card_h);
    for i in 0..NAV {
        let (x, y, iw, ih) = nav_rect(i);
        if i == sel {
            win.fill(x, y, iw, ih, accent);
        }
        let col = if i == sel { ui::on_color(accent) } else { ui::text() };
        win.text(x + 12, y + 11, col, nav_label(i));
    }

    let cx: i16 = 192;
    let cw = (w - cx - 16).max(120);
    ui::card(win, cx, top, cw, card_h);
    let x0 = cx + 16;
    let xval = x0 + 128;
    let maxw = (cx + cw - 16 - xval).max(60);
    win.text(x0, top + 14, ui::accent(), nav_label(sel));
    if sel == 0 {
        win.text(x0 + 110, top + 14, ui::dim(),
                 ui::l("单击条目或左侧类别查看详情",
                       "Select an item or category for details"));
        draw_overview(win, st, x0, maxw);
    } else {
        let (rowh, _) = detail_geom(h);
        match sel {
            1 => draw_cpu(win, st, x0, top, rowh, maxw),
            2 => draw_board(win, st, x0, top, rowh, maxw),
            3 => draw_gpu(win, st, x0, top, rowh, maxw),
            4 => draw_mem(win, st, x0, top, rowh, maxw),
            5 => draw_fw(win, st, x0, top, rowh, maxw),
            _ => draw_os(win, st, x0, top, rowh, maxw),
        }
    }

    win.text(16, h - 26, ui::dim(),
             ui::l("↑↓ 选择 · 1-7 跳转 · 点击查看 · F5 刷新 · Esc 退出",
                   "Up/Down select · 1-7 jump · click · F5 refresh · Esc quit"));
    win.invalidate();
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] sysinfo up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let (wx, wy, cw, ch) = ui::window_size(sys_port, CW, CH);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("系统信息", "System Information"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, CW, CH);
    ui::init(sys_port);

    let mut accent = ui::accent();
    let mut state = reload(sys_port);
    let mut sel = 0usize;
    draw(&mut win, accent, sel, &state);

    loop {
        let mut redraw = false;
        let mut quit = false;
        while let Some(ev) = win.next_event() {
            match ev {
                wm::Ev::Close => {
                    win.destroy();
                    sys::exit(0);
                }
                wm::Ev::Key(k, _) => {
                    if k == wm::KEY_ESC {
                        quit = true;
                    } else if k == wm::KEY_UP {
                        sel = if sel == 0 { NAV - 1 } else { sel - 1 };
                        redraw = true;
                    } else if k == wm::KEY_DOWN {
                        sel = (sel + 1) % NAV;
                        redraw = true;
                    } else if k == wm::KEY_HOME {
                        sel = 0;
                        redraw = true;
                    } else if k == wm::KEY_END {
                        sel = NAV - 1;
                        redraw = true;
                    } else if k == wm::KEY_F5 {
                        state = reload(sys_port);
                        redraw = true;
                    } else if k >= b'1' as u32 && k <= b'7' as u32 {
                        sel = (k - b'1' as u32) as usize;
                        redraw = true;
                    }
                }
                wm::Ev::Mouse(m)
                    if m.kind == wm::MOUSE_DOWN && m.button == wm::BUTTON_LEFT =>
                {
                    let mut hit = false;
                    for i in 0..NAV {
                        if ui::inside(nav_rect(i), m.x, m.y) {
                            sel = i;
                            hit = true;
                            break;
                        }
                    }
                    if !hit && sel == 0 {
                        let (rowh, y0) = overview_geom(ui::ch());
                        let w = ui::cw();
                        for i in 0..6usize {
                            let ry = y0 + i as i16 * rowh - 6;
                            if ui::inside((208, ry, w - 208 - 16, rowh), m.x, m.y) {
                                sel = i + 1;
                                break;
                            }
                        }
                    }
                    redraw = true;
                }
                wm::Ev::Resize(w, h) => {
                    if ui::adopt_client_size(w as i16, h as i16) {
                        redraw = true;
                    }
                }
                _ => {}
            }
        }
        if quit {
            win.destroy();
            sys::exit(0);
        }
        if ui::poll(sys_port) {
            accent = ui::accent();
            redraw = true;
        }
        if redraw {
            draw(&mut win, accent, sel, &state);
        }
        sys::sleep_ticks(1);
    }
}
