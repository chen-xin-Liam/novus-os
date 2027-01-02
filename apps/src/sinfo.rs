//! Client of the kernel sysinfo service (kernel/sysinfo.h).
//!
//! Three applications need three different views of the same machine:
//! the file manager needs the built-in tree, the task manager needs the
//! scheduler's table, the settings panel needs the free memory and the
//! desktop accent. All of it is one port, one request/response pair per
//! view, and the kernel fills the answer in place.

use crate::ipc;

pub const PORT_NAME: &[u8] = b"sys\0";

pub const REQ_TASKS: u16 = 0x0301;
pub const REQ_FILES: u16 = 0x0302;
pub const REQ_STATS: u16 = 0x0303;
pub const REQ_ACCENT: u16 = 0x0304;
pub const REQ_SPAWN: u16 = 0x0305;
pub const REQ_THEME: u16 = 0x0306;
pub const REQ_KILL: u16 = 0x0307;
pub const REQ_NET: u16 = 0x0308;
pub const REQ_PING: u16 = 0x0309;
pub const REQ_TCP: u16 = 0x030A;
pub const REQ_TASKS2: u16 = 0x030B;
pub const REQ_TACT: u16 = 0x030C;
pub const REQ_NETDEVS: u16 = 0x030D;
pub const REQ_SPAWN_NAME: u16 = 0x030E;
pub const REQ_LANG: u16 = 0x030F;
pub const REQ_DISPLAY: u16 = 0x0318;
pub const REQ_NCSI: u16 = 0x031A;
pub const REQ_INSTALL: u16 = 0x031F;
pub const RSP_INSTALL: u16 = 0x0320;
pub const REQ_TERMS: u16 = 0x0321;
pub const RSP_TERMS: u16 = 0x0322;
pub const REQ_COMPONENT: u16 = 0x0323;
pub const RSP_COMPONENT: u16 = 0x0324;
pub const REQ_TUNE: u16 = 0x0329;
pub const RSP_TUNE: u16 = 0x032A;

pub const REQ_DOCK: u16 = 0x0327;
pub const RSP_DOCK: u16 = 0x0328;
pub const REQ_DISPLAY_CFG: u16 = 0x032F;
pub const RSP_DISPLAY_CFG: u16 = 0x0330;
pub const REQ_DISPLAY_MODES: u16 = 0x0331;
pub const RSP_DISPLAY_MODES: u16 = 0x0332;

/* Multi-monitor control ops (kernel/sysinfo.h). */
pub const DCFG_OP_QUERY: u32 = 0;
pub const DCFG_OP_SET_TOPOLOGY: u32 = 1;
pub const DCFG_OP_ENABLE: u32 = 2;
pub const DCFG_OP_SET_PRIMARY: u32 = 3;
pub const DCFG_OP_SET_RESOLUTION: u32 = 4;
pub const DCFG_OP_SET_POSITION: u32 = 5;
pub const DCFG_OP_PLACE: u32 = 6;
pub const DCFG_OP_AUTO_LAYOUT: u32 = 7;
pub const DCFG_OP_RESET: u32 = 8;
pub const DTOP_CLONE: u32 = 0;
pub const DTOP_EXTEND: u32 = 1;
pub const DREL_RIGHT: u32 = 0;
pub const DREL_LEFT: u32 = 1;
pub const DREL_ABOVE: u32 = 2;
pub const DREL_BELOW: u32 = 3;
pub const DFLAG_DIGITAL: u16 = 0x0001;
pub const DFLAG_PRIMARY: u16 = 0x0002;
pub const DFLAG_ENABLED: u16 = 0x0004;
pub const DFLAG_AVAILABLE: u16 = 0x0008;
pub const REQ_MONITOR: u16 = 0x0325;
pub const RSP_MONITOR: u16 = 0x0326;

pub const MONITOR_CPUS: usize = 4;

/// Live device/resource counters from kernel/sysinfo.h. All values are
/// cumulative since boot except the mostly-static NIC/CPU fields; the task
/// manager derives percentages and per-second rates from two samples.
#[repr(C)]
#[derive(Clone, Copy)]
pub struct Monitor {
    pub uptime: u64,
    pub cpu_total_ticks: u64,
    pub cpu_busy_ticks: u64,
    pub core_busy: [u64; MONITOR_CPUS],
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
    pub pad: [u8; 2],
}

const _: () = assert!(core::mem::size_of::<Monitor>() <= 128);

pub fn monitor(port: u64) -> Option<Monitor> {
    query(port, REQ_MONITOR, &[], RSP_MONITOR)?.read()
}

/// One graphics output, as the firmware described it.
#[repr(C)]
#[derive(Clone, Copy)]
pub struct DisplayOut {
    pub width: u32,
    pub height: u32,
    pub pref_width: u32,
    pub pref_height: u32,
    pub flags: u32,
}

/// Every graphics output the machine has.
#[repr(C)]
#[derive(Clone, Copy)]
pub struct Display {
    pub count: u32,
    pub out: [DisplayOut; 4],
    /// The display controller behind them, as the kernel's GPU probe
    /// named it ("Intel UHD Graphics 630").
    pub gpu: [u8; 24],
}

impl Display {
    /// The controller's name, or "" when the kernel found none. The
    /// field is ASCII, so a byte slice is enough - no decoding and no
    /// allocation on a no_std client.
    pub fn gpu_name(&self) -> &str {
        let mut n = 0usize;

        while n < self.gpu.len() && self.gpu[n] != 0 {
            n += 1;
        }
        core::str::from_utf8(&self.gpu[..n]).unwrap_or("")
    }
}

impl DisplayOut {
    /// A digital link: DP, eDP or HDMI. An analog one is VGA.
    pub fn digital(&self) -> bool {
        self.flags & 1 != 0
    }

    /// The output the desktop is drawn on.
    pub fn primary(&self) -> bool {
        self.flags & 2 != 0
    }
}

pub fn display(port: u64) -> Option<Display> {
    query(port, REQ_DISPLAY, &[], RSP_DISPLAY)?.read::<Display>()
}

/* ---- multi-monitor configuration ------------------------------------- */
#[repr(C)]
#[derive(Clone, Copy)]
pub struct DisplayCfgOut {
    pub width: u32,
    pub height: u32,
    pub refresh_mhz: u32,
    pub mode_count: u32,
    pub x: i16,
    pub y: i16,
    pub flags: u16,
    pub pad: u16,
}

impl DisplayCfgOut {
    pub fn digital(&self) -> bool { self.flags & DFLAG_DIGITAL != 0 }
    pub fn primary(&self) -> bool { self.flags & DFLAG_PRIMARY != 0 }
    pub fn enabled(&self) -> bool { self.flags & DFLAG_ENABLED != 0 }
    pub fn available(&self) -> bool { self.flags & DFLAG_AVAILABLE != 0 }
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct DisplayCfg {
    pub status: u32,
    pub topology: u32,
    pub count: u32,
    pub desktop_width: u32,
    pub desktop_height: u32,
    pub out: [DisplayCfgOut; 4],
}

#[repr(C)]
struct DisplayCfgReq {
    op: u32,
    index: u32,
    a: u32,
    b: u32,
    c: u32,
}

#[repr(C)]
struct DisplayModesReq {
    index: u32,
    offset: u32,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct DisplayMode {
    pub width: u32,
    pub height: u32,
    pub refresh_mhz: u32,
}

pub const DISPLAY_MODE_PAGE: usize = 8;

#[repr(C)]
#[derive(Clone, Copy)]
pub struct DisplayModes {
    pub status: u32,
    pub index: u32,
    pub total: u32,
    pub selected_width: u32,
    pub selected_height: u32,
    pub selected_refresh_mhz: u32,
    pub modes: [DisplayMode; DISPLAY_MODE_PAGE],
}

const _: () = assert!(core::mem::size_of::<DisplayCfg>() <= 128);
const _: () = assert!(core::mem::size_of::<DisplayModes>() <= 128);

/// Query or mutate the display topology. `op` is DCFG_OP_*, the rest are
/// op-specific integers (output index, width/height/refresh, x/y or rel).
pub fn display_cfg(port: u64, op: u32, index: u32, a: u32, b: u32, c: u32)
    -> Option<DisplayCfg> {
    let req = DisplayCfgReq { op, index, a, b, c };
    query(port, REQ_DISPLAY_CFG, ipc::bytes_of(&req), RSP_DISPLAY_CFG)?
        .read::<DisplayCfg>()
}

/// Fetch one page (8 entries) of the mode list of output `index`.
pub fn display_modes(port: u64, index: u32, offset: u32) -> Option<DisplayModes> {
    let req = DisplayModesReq { index, offset };
    query(port, REQ_DISPLAY_MODES, ipc::bytes_of(&req), RSP_DISPLAY_MODES)?
        .read::<DisplayModes>()
}

/* ---- device manager --------------------------------------------------- */

pub const REQ_DEVLIST: u16 = 0x031B;
pub const REQ_DEVFIELD: u16 = 0x031D;
pub const RSP_DEVLIST: u16 = 0x031C;
pub const RSP_DEVFIELD: u16 = 0x031E;

/// Nodes per reply, and the longest device name the kernel sends.
pub const DEV_RECS: usize = 3;
pub const DEV_NAME_MAX: usize = 32;

/// One device tree node. `parent` is the absolute index of the category
/// row, 0xFFFF for the root; the class/kind/status ids are the devtab.h
/// ABI, the words are ours.
#[repr(C)]
#[derive(Clone, Copy)]
pub struct DevRec {
    pub parent: u16,
    pub class_id: u8,
    pub status: u8,
    pub kind: u8,
    pub idx: u8,
    pub flags: u8,
    pub pad: u8,
    pub name: [u8; DEV_NAME_MAX],
}

impl DevRec {
    pub fn name(&self) -> &str {
        named(&self.name)
    }
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct DevsRsp {
    pub h: ListHdr,
    pub rec: [DevRec; DEV_RECS],
}

/// Property fields per reply, and the value buffer size.
pub const DEVF_RECS: usize = 2;
pub const DEVF_VALUE_MAX: usize = 56;

#[repr(C)]
struct DevFieldReq {
    dev: u16,
    tab: u8,
    index: u8,
    pad: u32,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct DevField {
    pub key: u8,
    pub group: u8,
    pub pad: u16,
    pub value: [u8; DEVF_VALUE_MAX],
}

impl DevField {
    pub fn value(&self) -> &str {
        named(&self.value)
    }
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct DevFieldsRsp {
    pub h: ListHdr,
    pub rec: [DevField; DEVF_RECS],
}

pub fn devices(port: u64, index: u16) -> Option<DevsRsp> {
    let req = ListReq {
        index,
        max: DEV_RECS as u8,
        dir: 0xFF,
        pad: 0,
    };
    query(port, REQ_DEVLIST, ipc::bytes_of(&req), RSP_DEVLIST)?.read()
}

pub fn dev_fields(port: u64, dev: u16, tab: u8, index: u8) -> Option<DevFieldsRsp> {
    let req = DevFieldReq {
        dev,
        tab,
        index,
        pad: 0,
    };
    query(port, REQ_DEVFIELD, ipc::bytes_of(&req), RSP_DEVFIELD)?.read()
}

/// Language reply: current value and a version that changes on every set.
#[repr(C)]
#[derive(Clone, Copy)]
pub struct Lang {
    pub lang: u32,
    pub version: u32,
}

#[repr(C)]
#[derive(Clone, Copy)]
struct LangReq {
    set: u32,
    value: u32,
}

pub fn lang(port: u64) -> Option<Lang> {
    query(port, REQ_LANG, &[], RSP_OK)?.read::<Lang>()
}

/// Language for the periodic refresh: never waits, same contract as theme_now.
pub fn lang_now(port: u64) -> Option<Lang> {
    query_now(port, REQ_LANG, &[], RSP_OK)?.read::<Lang>()
}

pub fn set_lang(port: u64, lang: u32) -> Option<Lang> {
    let q = LangReq { set: 1, value: lang };

    query(port, REQ_LANG, ipc::bytes_of(&q), RSP_OK)?.read::<Lang>()
}

pub const RSP_OK: u16 = 0x0310;
pub const RSP_TASKS: u16 = 0x0311;
pub const RSP_FILES: u16 = 0x0312;
pub const RSP_STATS: u16 = 0x0313;
pub const RSP_ACCENT: u16 = 0x0314;
pub const RSP_THEME: u16 = 0x0315;
pub const RSP_NET: u16 = 0x0316;
pub const RSP_TASKS2: u16 = 0x0317;
pub const RSP_DISPLAY: u16 = 0x0319;
pub const RSP_ERR: u16 = 0x03FF;

/* Request and response type values are wire-level IDs shared with the
 * kernel service, not Rust enum ordinals. Keep them stable across client
 * releases so older built-in apps can still interpret service replies. */
pub const DIR_APPS: u8 = 0;
pub const DIR_DEV: u8 = 1;
pub const DIR_PROC: u8 = 2;
pub const DIR_EXE: u8 = 3;

pub const KIND_APP: u8 = 1;
pub const KIND_DEV: u8 = 2;
pub const KIND_VIRT: u8 = 3;
pub const KIND_EXE: u8 = 4;

pub const RECS: usize = 3;

#[repr(C)]
#[derive(Clone, Copy)]
pub struct ListHdr {
    pub total: u16,
    pub n: u8,
    pub pad: u8,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct TaskRec {
    pub pid: u64,
    pub ticks: u32,
    pub exit_code: i32,
    pub state: u8,
    pub slice: u8,
    pub name: [u8; 14],
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct TasksRsp {
    pub h: ListHdr,
    pub rec: [TaskRec; RECS],
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct FileRec {
    pub size: u32,
    pub kind: u8,
    pub pad: [u8; 3],
    pub name: [u8; 24],
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct FilesRsp {
    pub h: ListHdr,
    pub rec: [FileRec; RECS],
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct Stats {
    pub uptime: u64,
    pub free_kb: u64,
    pub total_kb: u64,
    pub tasks: u32,
    pub windows: u32,
    pub ipc_sent: u32,
    pub ipc_drop: u32,
    pub accent: u32,
    pub wallpaper: u32,
}

/// Accent, wallpaper and the light/dark state (sysinfo_theme_rsp_t).
/// `mode` is the user's choice (0 light, 1 dark, 2 auto); `resolved` is
/// what that choice means right now; `version` increments on every change.
#[repr(C)]
#[derive(Clone, Copy)]
pub struct Theme {
    pub accent: u32,
    pub wallpaper: u32,
    pub mode: u32,
    pub resolved: u32,
    pub version: u32,
}

/// Theme ids for set_theme().
pub const THEME_ACCENT: u8 = 0;
pub const THEME_WALLPAPER: u8 = 1;
pub const THEME_MODE: u8 = 2;

/// Dock shell configuration (sysinfo_dock_rsp_t).
#[repr(C)]
#[derive(Clone, Copy)]
pub struct DockConfig {
    pub version: u32,
    pub align: u8,
    pub size: u8,
    pub opacity: u8,
    pub auto_hide: u8,
    pub show_search: u8,
    pub show_tray: u8,
    pub show_clock: u8,
    pub show_dots: u8,
    pub pad: [u8; 4],
}

pub const DOCK_ALIGN_CENTER: u8 = 0;
pub const DOCK_ALIGN_LEFT: u8 = 1;
pub const DOCK_ALIGN_RIGHT: u8 = 2;
pub const DOCK_SIZE_SMALL: u8 = 0;
pub const DOCK_SIZE_MEDIUM: u8 = 1;
pub const DOCK_SIZE_LARGE: u8 = 2;
pub const DOCK_GLASS: u8 = 0;
pub const DOCK_FROSTED: u8 = 1;
pub const DOCK_SOLID: u8 = 2;
pub const DOCK_SET_ALIGN: u8 = 0;
pub const DOCK_SET_SIZE: u8 = 1;
pub const DOCK_SET_OPACITY: u8 = 2;
pub const DOCK_SET_AUTO_HIDE: u8 = 3;
pub const DOCK_SET_SHOW_SEARCH: u8 = 4;
pub const DOCK_SET_SHOW_TRAY: u8 = 5;
pub const DOCK_SET_SHOW_CLOCK: u8 = 6;
pub const DOCK_SET_SHOW_DOTS: u8 = 7;
pub const DOCK_SET_RESET: u8 = 8;

#[repr(C)]
struct DockReq {
    id: u8,
    pad: [u8; 3],
    value: u32,
}

/// Current dock shell configuration.
pub fn dock(port: u64) -> Option<DockConfig> {
    let req = DockReq {
        id: 0,
        pad: [0; 3],
        value: 0,
    };

    query(port, REQ_DOCK, ipc::bytes_of(&req), RSP_DOCK)?.read()
}

/// Apply one dock setting: DOCK_SET_* with the new value.
pub fn set_dock(port: u64, id: u8, value: u32) -> Option<DockConfig> {
    let req = DockReq {
        id,
        pad: [0; 3],
        value,
    };

    query(port, REQ_DOCK, ipc::bytes_of(&req), RSP_DOCK)?.read()
}

pub const MODE_LIGHT: u32 = 0;
pub const MODE_DARK: u32 = 1;
pub const MODE_AUTO: u32 = 2;

#[repr(C)]
struct ListReq {
    index: u16,
    max: u8,
    dir: u8,
    pad: u32,
}

#[repr(C)]
struct ThemeReq {
    id: u8,
    pad: [u8; 3],
    value: u32,
}

#[repr(C)]
struct AccentReq {
    rgb: u32,
    set: u8,
    pad: [u8; 3],
}

fn named(bytes: &[u8]) -> &str {
    let mut n = 0;

    while n < bytes.len() && bytes[n] != 0 {
        n += 1;
    }
    core::str::from_utf8(&bytes[..n]).unwrap_or("")
}

impl TaskRec {
    pub fn name(&self) -> &str {
        named(&self.name)
    }
}

impl FileRec {
    pub fn name(&self) -> &str {
        named(&self.name)
    }
}

/// Send a request and wait for the reply with `want`. Any other queued
/// message (a stray event) is discarded - the apps only ever wait for
/// their own reply here.
/// How long a service query may hold the caller, in timer ticks (10 ms each).
/// A window loop refreshes the theme and the language every 60 iterations, so
/// waiting for the reply without a bound parked the whole client - keyboard
/// and mouse included - for the full 5 s receive timeout, and every key typed
/// in that window was stashed until it expired: that is why a character in the
/// address bar only showed up after the next click. A slow or silent service
/// now costs at most a third of a second, and the next refresh retries.
const QUERY_WAIT_TICKS: u32 = 30;

/// Same wire exchange without ever giving up a tick. A cosmetic refresh (the
/// accent colour, the language) is not worth blocking a repaint for: the
/// window polls once a second, and a service that answers from another task
/// puts its reply in the inbox for the next poll to pick up. Waiting here made
/// every keystroke behind a refresh wait too, which is what the 30-tick bound
/// above only shortened.
fn query_now(port: u64, ty: u16, payload: &[u8], want: u16) -> Option<ipc::Msg> {
    if ipc::send(port, ty, ipc::F_SYNC, payload) != 0 {
        return None;
    }
    while let Some(m) = ipc::recv(0, false) {
        if m.ty == want {
            return Some(m);
        }
        if m.ty == RSP_ERR {
            return None;
        }
        let _ = ipc::stash_push(m);
    }
    None
}

fn query(port: u64, ty: u16, payload: &[u8], want: u16) -> Option<ipc::Msg> {
    if ipc::send(port, ty, ipc::F_SYNC, payload) != 0 {
        return None;
    }
    let mut waited = 0u32;
    loop {
        /* Drain what is already queued before sleeping. A kernel-side service
         * (sysinfo) posts its reply inside the send above, so the common case
         * answers here without giving up a tick at all. */
        while let Some(m) = ipc::recv(0, false) {
            if m.ty == want {
                return Some(m);
            }
            if m.ty == RSP_ERR {
                return None;
            }
            /* The WM sends its events to this same inbox. Keep them for the
             * window loop instead of eating a close or focus change while a
             * query is in flight. */
            let _ = ipc::stash_push(m);
        }
        if waited >= QUERY_WAIT_TICKS {
            return None;
        }
        waited += 1;
        crate::sys::sleep_ticks(1);
    }
}

pub fn tasks(port: u64, index: u16) -> Option<TasksRsp> {
    let req = ListReq {
        index,
        max: RECS as u8,
        dir: 0xFF,
        pad: 0,
    };
    query(port, REQ_TASKS, ipc::bytes_of(&req), RSP_TASKS)?.read()
}

pub fn files(port: u64, dir: u8, index: u16) -> Option<FilesRsp> {
    let req = ListReq {
        index,
        max: RECS as u8,
        dir,
        pad: 0,
    };
    query(port, REQ_FILES, ipc::bytes_of(&req), RSP_FILES)?.read()
}

pub fn stats(port: u64) -> Option<Stats> {
    query(port, REQ_STATS, &[], RSP_STATS)?.read()
}

pub fn set_accent(port: u64, rgb: u32) -> bool {
    let req = AccentReq {
        rgb,
        set: 1,
        pad: [0; 3],
    };

    query(port, REQ_ACCENT, ipc::bytes_of(&req), RSP_ACCENT).is_some()
}

pub fn accent(port: u64) -> Option<u32> {
    let req = AccentReq {
        rgb: 0,
        set: 0,
        pad: [0; 3],
    };

    query(port, REQ_ACCENT, ipc::bytes_of(&req), RSP_ACCENT)?.read()
}

/// Current accent and wallpaper.
pub fn theme(port: u64) -> Option<Theme> {
    let req = ThemeReq {
        id: 0,
        pad: [0; 3],
        value: 0,
    };

    query(port, REQ_THEME, ipc::bytes_of(&req), RSP_THEME)?.read()
}

/// Theme for the periodic refresh: answered inline by the kernel-side service,
/// or picked up by the next poll. Never waits.
pub fn theme_now(port: u64) -> Option<Theme> {
    let req = ThemeReq {
        id: 0,
        pad: [0; 3],
        value: 0,
    };

    query_now(port, REQ_THEME, ipc::bytes_of(&req), RSP_THEME)?.read()
}

/// Apply one theme value: THEME_ACCENT (rgb) or THEME_WALLPAPER (index).
pub fn set_theme(port: u64, id: u8, value: u32) -> Option<Theme> {
    let req = ThemeReq {
        id,
        pad: [0; 3],
        value,
    };

    query(port, REQ_THEME, ipc::bytes_of(&req), RSP_THEME)?.read()
}

/// End a task. 0 = terminated, -1 = no such task, -2 = refused (idle/spin),
/// -3 = it was already exiting.
pub fn kill(port: u64, pid: u64) -> Option<i32> {
    query(port, REQ_KILL, &pid.to_le_bytes(), RSP_OK)?.read::<i32>()
}

/* ---- network ---------------------------------------------------------- */

pub const LINK_ETHER: u8 = 1;
pub const LINK_FIBER: u8 = 2;
pub const LINK_WIFI: u8 = 3;

#[repr(C)]
#[derive(Clone, Copy)]
pub struct Net {
    pub ndev: u8,
    pub dhcp: u8,
    pub ping_state: u8,
    pub tcp_state: u8,
    pub ip: u32,
    pub mask: u32,
    pub gw: u32,
    pub rtt_ms: u32,
    pub tcp_bytes: u32,
    pub rx_pkts: u64,
    pub tx_pkts: u64,
    pub rx_err: u64,
    pub tx_err: u64,
    pub link: u8,
    pub state: u8,
    pub mac: [u8; 6],
    pub speed_mbps: u16,
    pub pad: u16,
    /// NCSI probe stage or verdict (0 idle, 1..3 running, 4 ok, 5..9 failure).
    pub ncsi: u8,
    pub ncsi_pad: u8,
    /// Status code of the last connecttest.txt response, 0 when none.
    pub http_code: u16,
    /// How long the probe has been running, or how long it took.
    pub ncsi_ms: u32,
    /// Controller name of the active device ("Intel Wi-Fi 6E AX211").
    pub model: [u8; 32],
}

impl Net {
    /// The controller name, empty when the kernel has no active device.
    pub fn model(&self) -> &str {
        let mut n = 0;
        while n < self.model.len() && self.model[n] != 0 {
            n += 1;
        }
        core::str::from_utf8(&self.model[..n]).unwrap_or("")
    }
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct NetDev {
    pub name: [u8; 10],
    pub link: u8,
    pub state: u8,
    pub mac: [u8; 6],
}

impl NetDev {
    pub fn name(&self) -> &str {
        let mut n = 0;
        while n < self.name.len() && self.name[n] != 0 {
            n += 1;
        }
        core::str::from_utf8(&self.name[..n]).unwrap_or("")
    }
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct NetDevs {
    pub n: u8,
    pub pad: [u8; 3],
    pub dev: [NetDev; 2],
}

pub fn net(port: u64) -> Option<Net> {
    query(port, REQ_NET, &[], RSP_NET)?.read()
}

pub fn netdevs(port: u64, index: u16) -> Option<NetDevs> {
    let req = ListReq {
        index,
        max: 2,
        dir: 0xFF,
        pad: 0,
    };
    query(port, REQ_NETDEVS, ipc::bytes_of(&req), RSP_NET)?.read()
}

// Wire values returned by net_ping_status() in drivers/net/net.c.
pub const PING_ARP: u8 = 1;
pub const PING_SENT: u8 = 2;
pub const PING_OK: u8 = 3;
pub const PING_TIMEOUT: u8 = 4;

pub fn ping(port: u64, ip: u32) -> Option<i32> {
    query(port, REQ_PING, &ip.to_le_bytes(), RSP_OK)?.read::<i32>()
}

/// Start the NCSI probe (http://ncsi.novus-os.ryzn.pro/connecttest.txt).
/// The verdict arrives in the [Net] snapshot, not in this reply.
pub fn ncsi(port: u64) -> Option<i32> {
    query(port, REQ_NCSI, &[], RSP_OK)?.read::<i32>()
}

pub fn tcp_test(port: u64, ip: u32, tcp_port: u16) -> Option<i32> {
    let mut p = [0u8; 6];
    p[0..4].copy_from_slice(&ip.to_le_bytes());
    p[4..6].copy_from_slice(&tcp_port.to_le_bytes());
    query(port, REQ_TCP, &p, RSP_OK)?.read::<i32>()
}

/* ---- rich task records ------------------------------------------------ */

/// Rich task record for the task manager, 40 bytes to fit three records in one
/// 128-byte IPC payload. `disk_kb`/`net_rx_kb`/`net_tx_kb` are cumulative KB.
#[repr(C)]
#[derive(Clone, Copy)]
pub struct Task2 {
    pub pid: u32,
    pub ppid: u32,
    pub cpu_ticks: u32,
    pub mem_pages: u32,
    pub disk_kb: u32,
    pub net_rx_kb: u32,
    pub net_tx_kb: u32,
    pub state: u8,
    pub prio: u8,
    pub name: [u8; 10],
}

impl Task2 {
    pub fn name(&self) -> &str {
        let mut n = 0;
        while n < self.name.len() && self.name[n] != 0 {
            n += 1;
        }
        core::str::from_utf8(&self.name[..n]).unwrap_or("")
    }
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct Tasks2Rsp {
    pub total: u16,
    pub n: u8,
    pub pad: u8,
    pub rec: [Task2; 3],
}

/// The kernel's `sysinfo_tasks2_t` is `u16 total, u8 n, u8 pad` followed by
/// three `sched_info2_t` (40 bytes each) - no padding word in between, so the
/// first record sits at byte 4. It used to carry an extra `UINT32 pad0` and
/// every field arrived one field late (empty name column, state read as 0).
/// kernel/sysinfo.c asserts the same numbers from its side.
const _: () = assert!(core::mem::size_of::<Tasks2Rsp>() == 4 + 3 * 40);
const _: () = assert!(core::mem::size_of::<Task2>() == 40);

pub const TACT_KILL: u8 = 0;
pub const TACT_SUSPEND: u8 = 1;
pub const TACT_RESUME: u8 = 2;

pub fn tasks2(port: u64, index: u16) -> Option<Tasks2Rsp> {
    let req = ListReq {
        index,
        max: 3,
        dir: 0xFF,
        pad: 0,
    };
    query(port, REQ_TASKS2, ipc::bytes_of(&req), RSP_TASKS2)?.read()
}

pub fn task_action(port: u64, pid: u64, action: u8) -> Option<i32> {
    let mut p = [0u8; 12];
    p[0..8].copy_from_slice(&pid.to_le_bytes());
    p[8] = action;
    query(port, REQ_TACT, &p, RSP_OK)?.read::<i32>()
}

/// Start built-in application `which` (index into the kernel's app table).
/// 0 = started, negative = refused (APPS_ERUNNING is -100), None = no
/// answer.
pub fn spawn(port: u64, which: u8) -> Option<i32> {
    query(port, REQ_SPAWN, &[which], RSP_OK)?.read::<i32>()
}

/// Start a built-in application by name. Preferred over `spawn`: the
/// table gained the installer, so indices are no longer a stable ABI.
pub fn spawn_name(port: u64, name: &str) -> Option<i32> {
    let mut p = [0u8; 16];
    let bytes = name.as_bytes();
    let mut n = bytes.len().min(p.len() - 1);

    while n > 0 && n < bytes.len() && (bytes[n] & 0xC0) == 0x80 {
        n -= 1;
    }
    p[..n].copy_from_slice(&bytes[..n]);
    query(port, REQ_SPAWN_NAME, &p, RSP_OK)?.read::<i32>()
}

/// Whether the boot stage staged SYSTEM.IMG and ESP.IMG. Callers use this
/// before offering the installer, so an installed disk never shows an entry
/// that can only fail.
pub fn install_available(port: u64) -> bool {
    match query(port, REQ_INSTALL, &[], RSP_INSTALL) {
        Some(m) => m.read::<u32>().unwrap_or(0) != 0,
        None => false,
    }
}

/// Terms of Use acceptance state, mirrored from sysinfo_terms_rsp_t.
#[repr(C)]
#[derive(Clone, Copy)]
pub struct Terms {
    pub accepted: u32,
    pub count: u32,
    pub version: [u8; 16],
}

impl Terms {
    pub fn version_str(&self) -> &str {
        let n = self.version.iter().position(|b| *b == 0).unwrap_or(16);
        core::str::from_utf8(&self.version[..n]).unwrap_or("")
    }
}

#[repr(C)]
#[derive(Clone, Copy)]
struct TermsReq {
    set: u32,
}

pub fn terms(port: u64) -> Option<Terms> {
    query(port, REQ_TERMS, &[], RSP_TERMS)?.read::<Terms>()
}

pub fn accept_terms(port: u64) -> Option<Terms> {
    let q = TermsReq { set: 1 };
    query(port, REQ_TERMS, ipc::bytes_of(&q), RSP_TERMS)?.read::<Terms>()
}

/// One component's version and custom content, mirrored from
/// sysinfo_component_rsp_t.
#[repr(C)]
#[derive(Clone, Copy)]
pub struct ComponentInfo {
    pub count: u32,
    pub enabled: u32,
    pub id: [u8; 24],
    pub kind: [u8; 8],
    pub version: [u8; 16],
    pub custom: [u8; 64],
}

impl ComponentInfo {
    fn field(buf: &[u8]) -> &str {
        let n = buf.iter().position(|b| *b == 0).unwrap_or(buf.len());
        core::str::from_utf8(&buf[..n]).unwrap_or("")
    }
    pub fn id_str(&self) -> &str { Self::field(&self.id) }
    pub fn kind_str(&self) -> &str { Self::field(&self.kind) }
    pub fn version_str(&self) -> &str { Self::field(&self.version) }
    pub fn custom_str(&self) -> &str { Self::field(&self.custom) }
}

#[repr(C)]
#[derive(Clone, Copy)]
struct ComponentReq {
    index: u32,
}

pub fn component(port: u64, index: u32) -> Option<ComponentInfo> {
    let q = ComponentReq { index };
    query(port, REQ_COMPONENT, ipc::bytes_of(&q), RSP_COMPONENT)?.read::<ComponentInfo>()
}

/* ---- low-level scheduler tuning (TUNE) -------------------------------- */

pub const TUNE_ID_PRIO: u8 = 1;
pub const TUNE_ID_SLICE: u8 = 2;
pub const TUNE_ID_MODE: u8 = 3;
pub const TUNE_ID_RESET: u8 = 4;

pub const TUNE_PRIO_IDLE: u8 = 0;
pub const TUNE_PRIO_LOW: u8 = 1;
pub const TUNE_PRIO_NORMAL: u8 = 2;
pub const TUNE_PRIO_HIGH: u8 = 3;

pub const TUNE_MODE_BALANCED: u32 = 0;
pub const TUNE_MODE_LATENCY: u32 = 1;
pub const TUNE_MODE_THROUGHPUT: u32 = 2;

/// Reply to a TUNE request. Layout matches `sysinfo_tune_rsp_t` in
/// kernel/sysinfo.h: 40 bytes, naturally aligned.
#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct TuneRsp {
    pub pid: u64,
    pub supported: u32,
    pub mode: u32,
    pub prio: u8,
    pub pad: [u8; 3],
    pub slice: u32,
    pub effective: u32,
    pub dispatches: u32,
    pub ticks: u32,
    pub base_slice: u32,
}

const _: () = assert!(core::mem::size_of::<TuneRsp>() == 40);

/// Apply one setting: pid 0 targets the calling task for task ids; for
/// TUNE_ID_MODE pid is ignored and value is the global mode.
pub fn tune_set(port: u64, pid: u64, id: u8, value: u16) -> Option<TuneRsp> {
    tune_req(port, pid, id, 1, value)
}

/// Query current tuning: for TUNE_ID_MODE returns the global mode snapshot;
/// for task ids returns that task's priority/slice/counters (pid 0 = self).
pub fn tune(port: u64, pid: u64, id: u8) -> Option<TuneRsp> {
    tune_req(port, pid, id, 0, 0)
}

fn tune_req(port: u64, pid: u64, id: u8, set: u8, value: u16) -> Option<TuneRsp> {
    let mut p = [0u8; 16];

    p[0..8].copy_from_slice(&pid.to_le_bytes());
    p[8] = id;
    p[9] = set;
    p[10..12].copy_from_slice(&value.to_le_bytes());
    query(port, REQ_TUNE, &p, RSP_TUNE)?.read::<TuneRsp>()
}
