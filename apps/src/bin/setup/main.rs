//! Novus OS - graphical installer (M11).
//!
//! Seven pages over the kernel's install service: language, licence, disk,
//! plan, confirm, progress, result. The app owns no disk logic - it asks
//! the kernel for candidates, shows why a disk is greyed out, and drives
//! the copy one bounded step at a time so this window keeps repainting.
//!
//! Language: the buttons call SYSINFO_REQ_LANG, which switches the
//! renderer for every window (including this one) and is persisted by the
//! kernel when the root is writable. Text drawn here only needs the lookup
//! to happen at draw time, which the kernel does.
//!
//! Destructive actions are gated twice: the kernel only accepts calls
//! from the process apps_launch() started as "setup", and this app
//! requires an explicit tick on the confirmation page.

#![no_std]
#![no_main]

use novus_apps::{install, ipc, lang, sinfo, sys, terms_text, ui, wm};

const FOOT_Y: i16 = 548;

/// The footer is already authored in design space: scale it once.
fn foot_y() -> i16 { ui::px(FOOT_Y) }

// Match BLKDEV_MAX_DEVICES in include/novus/block.h.
const MAX_DISKS: usize = 16;
const DISKS_PER_PAGE: usize = 5;

#[derive(Clone, Copy, PartialEq)]
enum Page {
    Language,
    License,
    Disk,
    Plan,
    Confirm,
    Progress,
    Done,
    Fail,
}

const STEPS: [(&str, &str); 7] = [
    ("語言", "Language"), ("條款", "Terms"), ("磁碟", "Disk"), ("分割", "Layout"),
    ("確認", "Confirm"), ("進度", "Progress"), ("完成", "Result"),
];

fn step_of(p: Page) -> usize {
    match p {
        Page::Language => 0,
        Page::License => 1,
        Page::Disk => 2,
        Page::Plan => 3,
        Page::Confirm => 4,
        Page::Progress => 5,
        Page::Done | Page::Fail => 6,
    }
}

struct App {
    win: wm::Win,
    page: Page,
    disks: [install::Disk; MAX_DISKS],
    slot: [u8; MAX_DISKS],
    n_disks: usize,
    sel: usize,
    confirmed: bool,
    accepted: bool,
    terms_scroll: usize,
    plan: [install::Part; PLAN_MAX],
    n_plan: usize,
    plan_sel: usize,
    started: bool,
    prog: install::Progress,
    sys_port: u64,
    frame: u32,
    menu: ui::Menu,
}

// Device capacities and plan lengths are in 512-byte sectors. Keep the
// conversion in u64, including the fractional part of a GiB.
fn fmt_mib(sectors: u64, buf: &mut [u8; 24]) -> &str {
    let mib = sectors / MIB_SECTORS;
    let gib = mib >= 1024;
    let mut whole = if gib { mib / 1024 } else { mib };
    let mut pos = buf.len() - 4;
    buf[pos..].copy_from_slice(if gib { b" GiB" } else { b" MiB" });
    if gib {
        let fraction = (mib % 1024) * 100 / 1024;
        pos -= 3;
        buf[pos] = b'.';
        buf[pos + 1] = b'0' + (fraction / 10) as u8;
        buf[pos + 2] = b'0' + (fraction % 10) as u8;
    }
    loop {
        pos -= 1;
        buf[pos] = b'0' + (whole % 10) as u8;
        whole /= 10;
        if whole == 0 { break; }
    }
    core::str::from_utf8(&buf[pos..]).unwrap_or("")
}

fn scan(app: &mut App) {
    // Never carry a layout or erase confirmation across a rescan.
    app.confirmed = false;
    app.n_plan = 0;
    app.plan_sel = 0;
    let n = install::count().min(MAX_DISKS as i64);

    app.n_disks = 0;
    app.sel = 0;
    let mut picked = false;
    let mut i = 0i64;
    while i < n && app.n_disks < MAX_DISKS {
        if let Some(d) = install::disk(i as u8).filter(|d| d.reason != install::E_PARTITION) {
            if d.eligible != 0 && !picked {
                app.sel = app.n_disks;
                picked = true;
            }
            app.disks[app.n_disks] = d;
            app.slot[app.n_disks] = i as u8;
            app.n_disks += 1;
        }
        i += 1;
    }
}

const PLAN_MAX: usize = 4;
const FS_NOVUS: u8 = 0;
const FS_NTFS: u8 = 1;
const MIB_SECTORS: u64 = 2048; /* 1 MiB in 512-byte sectors */

// Round down to full MiB and keep the last MiB for the backup GPT. All
// boundaries then work on both 512-byte and 4096-byte native blocks.
fn plan_limit(sectors: u64) -> u64 {
    (sectors / MIB_SECTORS).saturating_sub(1) * MIB_SECTORS
}

fn plan_default(sectors: u64) -> ([install::Part; PLAN_MAX], usize) {
    // Reserve the full 32 MiB installation template even on a 64 MiB disk.
    let esp = (if sectors < 320 * MIB_SECTORS { 32 } else { 64 }) * MIB_SECTORS;
    let start = MIB_SECTORS + esp;
    let avail = plan_limit(sectors).saturating_sub(start);
    let sys = core::cmp::min(512 * MIB_SECTORS, avail);
    let mut p = [install::Part::new(0, 0, 0, 0, ""); PLAN_MAX];
    p[0] = install::Part::new(MIB_SECTORS, esp, install::PART_ESP, 0, "EFI");
    p[1] = install::Part::new(start, sys, install::PART_SYSTEM, FS_NOVUS, "NOVUS");
    if avail - sys >= 64 * MIB_SECTORS {
        p[2] = install::Part::new(start + sys, avail - sys, install::PART_DATA, FS_NTFS, "DATA");
        (p, 3)
    } else {
        (p, 2)
    }
}

fn plan_normalize(app: &mut App) {
    let mut next = MIB_SECTORS;
    for part in &mut app.plan[..app.n_plan] {
        part.first_sector = next;
        next += part.sectors;
    }
}

fn plan_resize(app: &mut App, delta_mib: i32) {
    let i = app.plan_sel;
    if i >= app.n_plan || app.sel >= app.n_disks || app.plan[i].role == install::PART_ESP {
        return;
    }
    let delta = u64::from(delta_mib.unsigned_abs()) * MIB_SECTORS;
    let min = (if app.plan[i].role == install::PART_SYSTEM { 128 } else { 64 }) * MIB_SECTORS;
    // Grow into free space or borrow from the following DATA partition.
    // Shrinking the last partition must leave space for "Add data".
    if delta_mib > 0 {
        let last = app.plan[app.n_plan - 1];
        let end = last.first_sector + last.sectors;
        let free = plan_limit(app.disks[app.sel].sectors).saturating_sub(end);
        if delta > free {
            let borrow = delta - free;
            if i + 1 == app.n_plan || app.plan[i + 1].sectors < borrow + 64 * MIB_SECTORS {
                return;
            }
            app.plan[i + 1].sectors -= borrow;
        }
        app.plan[i].sectors += delta;
    } else {
        if app.plan[i].sectors < min + delta {
            return;
        }
        app.plan[i].sectors -= delta;
        if i + 1 < app.n_plan {
            app.plan[i + 1].sectors += delta;
        }
    }
    plan_normalize(app);
}

fn valid_layout(plan: &[install::Part]) -> bool {
    // Both stage3 and kmain look up the first NovusFS partition by type.
    // Formatting NTFS successfully does not make it a persistent root.
    plan.len() >= 2
        && plan[0].role == install::PART_ESP
        && plan[1].role == install::PART_SYSTEM
        && plan[1].fs == FS_NOVUS
        && plan.iter().all(|p| p.sectors > 0)
        && plan[2..].iter().all(|p| {
            p.role == install::PART_DATA && matches!(p.fs, FS_NOVUS | FS_NTFS)
        })
}

fn selected_data(app: &mut App) -> Option<&mut install::Part> {
    app.plan[..app.n_plan].get_mut(app.plan_sel).filter(|p| p.role == install::PART_DATA)
}

fn plan_toggle_fs(app: &mut App) {
    if let Some(part) = selected_data(app) {
        part.fs = if part.fs == FS_NOVUS { FS_NTFS } else { FS_NOVUS };
    }
}

fn plan_add_data(app: &mut App) {
    if app.n_plan >= PLAN_MAX {
        return;
    }
    let Some(last) = app.plan[..app.n_plan].last() else { return };
    let data_first = last.first_sector + last.sectors;
    if let Some(d) = app.disks[..app.n_disks].get(app.sel) {
        let rest = plan_limit(d.sectors).saturating_sub(data_first);
        if rest >= 64 * MIB_SECTORS {
            app.plan[app.n_plan] =
                install::Part::new(data_first, rest, install::PART_DATA, FS_NTFS, "DATA");
            app.n_plan += 1;
            app.plan_sel = app.n_plan - 1;
        }
    }
}

fn plan_remove_data(app: &mut App) {
    if app.n_plan <= 2 {
        return;
    }
    let last = app.n_plan - 1;
    if app.plan[last].role != install::PART_DATA {
        return;
    }
    app.n_plan = last;
    if app.plan_sel >= app.n_plan {
        app.plan_sel = app.n_plan - 1;
    }
    plan_normalize(app);
}

fn sidebar(w: &mut wm::Win, page: Page) {
    w.fill(0, ui::px(0), ui::nav_w(), ui::ch(), ui::card_bg());
    w.fill(ui::nav_w() - 1, ui::px(0), 1, ui::ch(), ui::line());
    w.text_big(24, 22, ui::text(), "Novus OS");
    w.text(24, ui::px(50), ui::dim(), ui::l("系统安装程序", "System installer"));

    let cur = step_of(page);
    let mut i = 0;
    while i < 7 {
        let y = 86 + i as i16 * ui::px(40);
        let done = i < cur;
        let active = i == cur;

        if done {
            w.round_fill(28, y, 20, 20, 10, ui::accent());
            w.shape(wm::OP_HLINE, 32, y + 9, 4, 2, ui::on_accent());
            w.shape(wm::OP_HLINE, 35, y + 6, 7, 2, ui::on_accent());
        } else if active {
            w.round_fill(28, y, 20, 20, 10, ui::accent());
            let mut d = [0u8; 2];
            d[0] = b'1' + i as u8;
            w.text(34, y + 3, ui::on_accent(),
                   core::str::from_utf8(&d[..1]).unwrap_or(""));
        } else {
            w.round_frame(28, y, 20, 20, 10, ui::line());
            let mut d = [0u8; 2];
            d[0] = b'1' + i as u8;
            w.text(34, y + 3, ui::dim(),
                   core::str::from_utf8(&d[..1]).unwrap_or(""));
        }
        w.text(58, y + 3, if active { ui::text() } else { ui::dim() },
               ui::l(STEPS[i].0, STEPS[i].1));
        i += 1;
    }

    w.text(24, ui::ch() - 42, ui::dim(), ui::l("内核安装服务", "Kernel install service"));
    w.text(24, ui::ch() - 24, ui::dim(), ui::l("写入前会再次确认", "You will confirm again before writing"));
    let v = env!("NOVUS_VERSION");
    w.text(ui::nav_w() - 14 - ui::width(v), ui::ch() - 24, ui::dim(), v);
}

fn header(w: &mut wm::Win, title: &str, subtitle: &str) {
    w.text_big(ui::content_x(), 12, ui::text(), title);
    w.text(ui::content_x(), ui::px(52), ui::dim(), subtitle);
    w.fill(ui::content_x(), ui::px(78), ui::content_w(), 1, ui::line());
    w.round_fill(ui::content_x(), ui::px(78), 44, 3, 2, ui::accent());
}

fn footer_hint(w: &mut wm::Win, hint: &str) {
    w.text(ui::content_x(), foot_y() - 22, ui::dim(), hint);
}

fn primary(w: &mut wm::Win, x: i16, label: &str, enabled: bool) -> (i16, i16, i16, i16) {
    let color = if enabled { ui::accent() } else { ui::line() };

    ui::button(w, x, foot_y(), 176, 36, label, color)
}

fn primary_hit(x: i16, y: i16) -> bool {
    /* The button primary() draws is 176x36 at foot_y(): the hit rect has to
     * be that rect and nothing more. It used to be open on the right and the
     * bottom, so the blank strip under the footer - and, on the pages that
     * test it without a y guard first, any click on the right edge of the
     * page - counted as "next". */
    let bx = ui::content_x() + ui::content_w() - 176;

    x >= bx && x < bx + 176 && y >= foot_y() && y < foot_y() + 36
}

fn step_mark(w: &mut wm::Win, x: i16, y: i16, done: bool, active: bool) {
    if done {
        w.round_fill(x, y, 18, 18, 9, ui::accent());
        w.shape(wm::OP_HLINE, x + 4, y + 10, 4, 2, ui::on_accent());
        w.shape(wm::OP_HLINE, x + 7, y + 6, 7, 2, ui::on_accent());
    } else if active {
        w.round_fill(x, y, 18, 18, 9, ui::accent());
        w.round_fill(x + 7, y + 7, 4, 4, 2, ui::on_accent());
    } else {
        w.round_frame(x, y, 18, 18, 9, ui::line());
    }
}

fn choose_language(app: &mut App, want: u32) {
    let previous = lang::get();
    if app.sys_port == 0 {
        lang::set(want);
    } else if let Some(reply) = sinfo::set_lang(app.sys_port, want) {
        lang::set(reply.lang);
    }
    if lang::get() != previous {
        app.accepted = false;
        app.terms_scroll = 0;
    }
}

/// Language buttons: two columns, as many rows as the registry needs.
fn language_button(i: usize) -> (i16, i16, i16, i16) {
    let gap = ui::px(20);
    let row_gap = ui::px(12);
    let width = (ui::content_w() - 3 * gap) / 2;
    (ui::content_x() + gap + (i as i16 % 2) * (width + gap),
     ui::px(168) + (i as i16 / 2) * (ui::px(52) + row_gap),
     width, ui::px(52))
}

fn draw_language(w: &mut wm::Win) {
    header(w, ui::l("选择安装语言", "Choose the installer language"),
           "Novus OS Setup");

    let n = lang::pack_count();
    let rows = (n + 1) / 2;
    let panel_h = 56 + rows as i16 * 64;
    ui::card(w, ui::content_x(), ui::px(112), ui::content_w(), ui::px(panel_h));
    w.text(ui::content_x() + 20, ui::px(132), ui::dim(),
           ui::l("选择语言后，安装界面会立即切换。",
                 "The installer switches language immediately."));

    let mut i = 0usize;
    while i < n {
        let (x, y, width, h) = language_button(i);
        let selected = lang::get() == i as u32;
        let label = lang::pack_native(i);

        if selected {
            w.round_fill(x, y, width, h, 8, ui::accent());
            w.text_big(x + (width - ui::width_big(label)) / 2, y + h / 2 - 16,
                       ui::on_accent(), label);
        } else {
            w.round_fill(x, y, width, h, 8, ui::card_bg());
            w.round_frame(x, y, width, h, 8, ui::line());
            w.text_big(x + (width - ui::width_big(label)) / 2, y + h / 2 - 16,
                       ui::text(), label);
        }
        i += 1;
    }

    let notes_y = 112 + panel_h + 18;
    w.text(ui::content_x(), ui::px(notes_y), ui::dim(),
           ui::l("安装程序会把一份完整的系统写入所选磁盘。",
                 "The installer writes a complete system to the selected disk."));
    w.text(ui::content_x(), ui::px(notes_y + 24), ui::dim(),
           ui::l("过程不联网，也不改动 UEFI 固件设置。",
                 "It does not use the network or change UEFI firmware settings."));

    primary(w, ui::content_x() + ui::content_w() - 176, ui::l("下一步", "Next"), true);
    footer_hint(w, ui::l("← → 選擇語言，Enter 繼續", "← → Choose language, Enter to continue"));
}

const TERMS_VISIBLE: usize = 7;

fn draw_license(w: &mut wm::Win, accepted: bool, scroll: usize) {
    header(w, ui::l("用户协议", "Licence agreement"),
           ui::l("继续前请阅读以下条款。", "Read the following before continuing."));

    ui::card(w, ui::content_x(), ui::px(96), ui::content_w(), ui::px(300));
    let lines = terms_text::lines(lang::get());
    let max_scroll = lines.len().saturating_sub(TERMS_VISIBLE);
    let top = scroll.min(max_scroll);
    let mut i = 0usize;
    while i < TERMS_VISIBLE && top + i < lines.len() {
        w.text(ui::content_x() + 20, ui::px(120 + i as i16 * 34), ui::dim(),
               lines[top + i]);
        i += 1;
    }
    /* Scroll indicator: which clause is at the top of the view. */
    let mut txt = [0u8; 32];
    let n = fmt_terms_range(&mut txt, top + 1, lines.len());
    w.text(ui::content_x() + ui::content_w() - 96, ui::px(366), ui::dim(),
           core::str::from_utf8(&txt[..n]).unwrap_or(""));

    let box_x = ui::content_x() + 20;
    let box_y = ui::px(416);
    w.round_fill(box_x, box_y, 22, 22, 5, if accepted { ui::accent() } else { ui::card_bg() });
    w.round_frame(box_x, box_y, 22, 22, 5, if accepted { ui::accent() } else { ui::line() });
    if accepted {
        w.shape(wm::OP_HLINE, box_x + 5, box_y + 11, 13, 1, ui::on_accent());
    }
    w.text(box_x + 34, box_y + 4, ui::text(),
           ui::l("我已阅读并同意", "I have read and agree"));

    ui::ghost(w, ui::content_x(), foot_y(), 140, 36, ui::l("返回", "Back"));
    primary(w, ui::content_x() + ui::content_w() - 176,
            ui::l("同意并继续", "Accept and continue"), accepted);
    footer_hint(w, ui::l("勾选后才能继续", "Tick the box to continue"));
}

/* "3/12" style page indicator for the scrollable terms. */
fn fmt_terms_range(buf: &mut [u8; 32], page: usize, total: usize) -> usize {
    let mut n = 0usize;
    let mut v = if page == 0 { 1 } else { page };
    let mut digits = [0u8; 5];
    let mut d = 0usize;
    loop {
        digits[d] = b'0' + (v % 10) as u8;
        d += 1;
        v /= 10;
        if v == 0 { break; }
    }
    while d > 0 {
        d -= 1;
        if n < buf.len() { buf[n] = digits[d]; n += 1; }
    }
    if n < buf.len() { buf[n] = b'/'; n += 1; }
    v = total;
    d = 0;
    loop {
        digits[d] = b'0' + (v % 10) as u8;
        d += 1;
        v /= 10;
        if v == 0 { break; }
    }
    while d > 0 {
        d -= 1;
        if n < buf.len() { buf[n] = digits[d]; n += 1; }
    }
    n
}

fn disk_page(sel: usize, count: usize) -> core::ops::Range<usize> {
    let start = sel / DISKS_PER_PAGE * DISKS_PER_PAGE;
    start..(start + DISKS_PER_PAGE).min(count)
}

fn disk_row(row: usize) -> (i16, i16, i16, i16) {
    (ui::content_x(), ui::px(94 + row as i16 * 58), ui::content_w(), ui::px(52))
}

fn disk_pager(next: bool) -> (i16, i16, i16, i16) {
    let width = ui::px(120);
    let offset = if next { ui::content_w() - width } else { 0 };
    (ui::content_x() + offset, ui::px(388), width, ui::px(32))
}

fn turn_disk_page(app: &mut App, next: bool) {
    let page = disk_page(app.sel, app.n_disks);
    if next && page.end < app.n_disks {
        app.sel = page.end;
    } else if !next && page.start > 0 {
        app.sel = page.start - DISKS_PER_PAGE;
    }
}

fn draw_disks(w: &mut wm::Win, disks: &[install::Disk], sel: usize) {
    header(w, ui::l("選擇磁碟", "Select a disk"),
           ui::l("只能選擇可用的整顆磁碟。灰色項目會顯示原因。",
                 "Only available whole disks can be used. Check the reason in each grey row."));
    let page = disk_page(sel, disks.len());
    for (row, i) in page.clone().enumerate() {
        let d = &disks[i];
        let (x, y, width, h) = disk_row(row);
        let available = d.eligible != 0;
        let selected = i == sel && available;
        w.round_fill(x, y, width, h, 8, if selected { ui::row_sel() } else { ui::card_bg() });
        w.round_frame(x, y, width, h, 8, if i == sel { ui::accent() } else { ui::line() });

        let kind = if d.flags & install::FLAG_REMOVABLE != 0 {
            ui::l("可移除", "Removable")
        } else {
            ui::l("固定式", "Fixed")
        };
        let mut size = [0u8; 24];
        let mut label = ui::Buf::new();
        label.s(d.label()).s("  ").s(fmt_mib(d.sectors, &mut size)).s("  ").s(kind);
        let reason = if available {
            ui::l("可用", "Available")
        } else {
            install::reason_text(d.reason)
        };
        let row_x = x + ui::px(16);
        let row_w = width - ui::px(32);
        w.text(row_x, y + h / 2 - 16, if available { ui::text() } else { ui::dim() },
               ui::fit(label.str(), row_w));
        w.text(row_x, y + h / 2, if available { ui::good() } else { ui::dim() },
               ui::fit(reason, row_w));
    }
    if disks.is_empty() {
        ui::empty(w, ui::content_x(), ui::px(110), ui::l("找不到整顆磁碟", "No whole disks found"));
    }
    if disks.len() > DISKS_PER_PAGE {
        for next in [false, true] {
            if (next && page.end < disks.len()) || (!next && page.start > 0) {
                let (x, y, width, h) = disk_pager(next);
                let label = if next { ui::l("下一頁", "Next page") } else { ui::l("上一頁", "Previous") };
                ui::ghost(w, x, y, width, h, label);
            }
        }
        let mut page_no = ui::Buf::new();
        page_no.num((sel / DISKS_PER_PAGE + 1) as u32).s(" / ")
               .num(((disks.len() - 1) / DISKS_PER_PAGE + 1) as u32);
        w.text(ui::content_x() + (ui::content_w() - ui::width(page_no.str())) / 2,
               ui::px(396), ui::dim(), page_no.str());
    }

    let selected = disks.get(sel).is_some_and(|d| d.eligible != 0);
    let refresh = !disks.iter().any(|d| d.eligible != 0);
    if selected {
        w.text(ui::content_x(), ui::px(444), ui::danger(),
               ui::l("安裝會清除整顆磁碟。請核對裝置名稱及容量。",
                     "Installation erases the entire disk. Check its name and capacity."));
    }
    let label = if refresh { ui::l("重新掃描", "Rescan") } else { ui::l("下一步", "Next") };
    primary(w, ui::content_x() + ui::content_w() - 176, label, refresh || selected);
    footer_hint(w, if refresh {
        ui::l("沒有可用磁碟。請確認連接狀態再重新掃描。", "No available disk. Check connections and rescan.")
    } else {
        ui::l("方向鍵選取磁碟，Page Up / Page Down 換頁", "Use arrows to select, Page Up / Page Down to turn pages.")
    });
}

fn draw_plan(w: &mut wm::Win, disk: Option<install::Disk>,
             plan: &[install::Part], n: usize, sel: usize) {
    header(w, ui::l("安装方案", "Installation plan"),
           ui::l("GPT 配置包含 EFI、系統區及最多兩個資料區。",
                 "GPT layout with EFI, system and up to two data partitions."));

    /* Every measurement on this page is scaled together with the text it has
     * to line up with. The two cards used to keep their authored heights
     * while the captions and rows went through px(): at this client's scale
     * (1120) "分区布局" landed exactly on the first partition row, so both
     * strings printed on top of each other, and "文件系统" was clipped by the
     * file-system buttons sitting 14 px under it. */
    ui::card(w, ui::content_x(), ui::px(96), ui::content_w(), ui::px(150));
    w.text(ui::content_x() + ui::px(20), ui::px(116), ui::text(), ui::l("文件系统", "File system"));

    let options = ["NovusFS", "NTFS", "FAT"];
    let selected_part = plan[..n].get(sel);
    let editable = selected_part.is_some_and(|p| p.role == install::PART_DATA);
    let format = selected_part.map(|p| if p.role == install::PART_ESP { 2 } else { p.fs });
    let mut i = 0usize;
    while i < 3 {
        let x = ui::content_x() + ui::px(20) + i as i16 * ui::px(190);
        let y = ui::px(144);
        let bw = ui::px(178);
        let bh = ui::px(42);
        let selected = format == Some(i as u8);
        let enabled = editable && i <= FS_NTFS as usize;

        if selected {
            w.round_fill(x, y, bw, bh, 8, ui::accent());
            w.text(x + ui::px(14), y + ui::px(14), ui::on_accent(), options[i]);
        } else {
            w.round_fill(x, y, bw, bh, 8, ui::card_bg());
            w.round_frame(x, y, bw, bh, 8, ui::line());
            w.text(x + ui::px(14), y + ui::px(14), if enabled { ui::text() } else { ui::dim() }, options[i]);
        }
        i += 1;
    }

    w.text(ui::content_x() + ui::px(20), ui::px(202), ui::dim(), if editable {
        ui::l("資料區可選 NovusFS 或 NTFS。", "Choose NovusFS or NTFS for this data partition.")
    } else {
        ui::l("EFI 固定使用 FAT，系統區固定使用 NovusFS。",
              "EFI uses FAT. The system partition requires NovusFS.")
    });

    ui::card(w, ui::content_x(), ui::px(262), ui::content_w(), ui::px(156));
    w.text(ui::content_x() + ui::px(20), ui::px(282), ui::text(), ui::l("分区布局", "Partition layout"));
    ui::divider(w, ui::content_x() + ui::px(20), ui::px(308), ui::content_w() - ui::px(40));
    let mut i = 0usize;
    while i < n {
        let y = ui::px(316) + i as i16 * ui::px(24);
        let role = match plan[i].role {
            install::PART_ESP => ui::l("EFI 系统分区", "EFI system partition"),
            install::PART_SYSTEM => ui::l("系统分区", "System partition"),
            _ => ui::l("数据分区", "Data partition"),
        };
        let fsn = if plan[i].role == install::PART_ESP {
            "FAT"
        } else if plan[i].fs == FS_NTFS {
            "NTFS"
        } else {
            "NovusFS"
        };
        if i == sel {
            w.round_frame(ui::content_x() + ui::px(16), y - ui::px(4),
                          ui::content_w() - ui::px(32), ui::px(22), 6, ui::accent());
        }
        w.text(ui::content_x() + ui::px(24), y, ui::text(), role);
        w.text(ui::content_x() + ui::px(240), y, ui::dim(), fsn);
        let mut sz = [0u8; 24];
        w.text(ui::content_x() + ui::content_w() - ui::px(110), y, ui::dim(),
               fmt_mib(plan[i].sectors, &mut sz));
        i += 1;
    }
    /* The key legend follows the card instead of sitting at design y=396,
     * which is inside the scaled card and landed on a fourth partition row. */
    w.text(ui::content_x() + ui::px(20), ui::px(430), ui::dim(),
           ui::l("↑↓ 選取  ←→ 調整  N 資料區格式  A 新增  X 移除末筆資料區",
                 "↑↓ Select  ←→ Resize  N Data format  A Add  X Remove last data"));

    if let Some(d) = disk {
        let mut sz = [0u8; 24];

        w.text(ui::content_x(), ui::px(460), ui::dim(), ui::l("目标磁盘", "Target disk"));
        w.text(ui::content_x() + ui::px(100), ui::px(460), ui::text(), d.label());
        let s = fmt_mib(d.sectors, &mut sz);
        let sw = ui::width(s);
        w.text(ui::content_x() + ui::content_w() - sw, ui::px(460), ui::dim(), s);
    }

    let fits = valid_layout(&plan[..n]);
    primary(w, ui::content_x() + ui::content_w() - 176, ui::l("继续", "Continue"), fits);
    footer_hint(w, if fits {
        ui::l("下一步需要确认整盘擦除", "The next page asks you to confirm the erase")
    } else {
        ui::l("請重新選擇磁碟並確認 NovusFS 系統區",
              "Select the disk again and check the NovusFS system partition.")
    });
}

fn draw_confirm(w: &mut wm::Win, disk: Option<install::Disk>, confirmed: bool) {
    header(w, ui::l("确认安装", "Confirm installation"),
           ui::l("这是最后一次可以返回的页面。",
                 "This is the last page you can go back from."));

    if let Some(d) = disk {
        let mut sz = [0u8; 24];

        /* Same rule as the plan page: the card has to grow with the lines it
         * contains, otherwise the last line ("分区表、引导分区与系统分区都将
         * 被重建") is cut by the card's own bottom border. */
        ui::card(w, ui::content_x(), ui::px(96), ui::content_w(), ui::px(150));
        w.text(ui::content_x() + 20, ui::px(116), ui::text(), ui::l("即将安装到", "Installing to"));
        w.text_big(ui::content_x() + 20, ui::px(144), ui::text(), d.label());
        let s = fmt_mib(d.sectors, &mut sz);
        w.text(ui::content_x() + 20, ui::px(184), ui::dim(), s);
        w.text(ui::content_x() + 20, ui::px(206), ui::dim(),
               ui::l("將重建 GPT、EFI 與 NovusFS 系統區，並格式化計畫中的資料區。",
                     "Rebuild GPT, EFI and NovusFS. Format all planned data partitions."));
    }

    /* One rect, two passes: the fill and the danger frame must stay on the
     * same row. The frame used to sit at the raw design y while the fill was
     * scaled, so on any client whose scale is not 1000 the red border floated
     * a few dozen pixels above its own panel and cut through the lines. */
    let warn_y = ui::px(266);
    w.round_fill(ui::content_x(), warn_y, ui::content_w(), ui::px(104), 10,
                 if ui::is_dark() { 0x003A1E1E } else { 0x00FDF0EF });
    w.round_frame(ui::content_x(), warn_y, ui::content_w(), ui::px(104), 10, ui::danger());
    w.text(ui::content_x() + 20, ui::px(286), ui::danger(),
           ui::l("整盘数据将被永久清除", "All data on the disk will be erased permanently"));
    w.text(ui::content_x() + 20, ui::px(312), ui::dim(),
           ui::l("无法撤销，也无法从本安装程序恢复。",
                 "This cannot be undone or recovered from the installer."));
    w.text(ui::content_x() + 20, ui::px(334), ui::dim(),
           ui::l("若 Windows 正在休眠或使用快速啟動，請返回並完整關機。",
                 "Windows hibernated or using Fast Startup? Go back and shut it down fully."));

    /* The tick box has to move with the panel above it: at 388 design it sat
     * clear of the panel, but the panel is scaled, so the raw row put the box
     * on top of the panel's bottom border and the border ran through it. */
    let box_x = ui::content_x() + 20;
    let box_y = ui::px(388);
    w.round_fill(box_x, box_y, 22, 22, 5, if confirmed { ui::accent() } else { ui::card_bg() });
    w.round_frame(box_x, box_y, 22, 22, 5, if confirmed { ui::accent() } else { ui::line() });
    if confirmed {
        w.shape(wm::OP_HLINE, box_x + 5, box_y + 11, 13, 1, ui::on_accent());
    }
    w.text(box_x + 34, box_y + 4, ui::text(),
           ui::l("我已知晓：目标磁盘上的全部数据会被清除",
                 "I understand that all data on the target disk will be erased."));

    ui::ghost(w, ui::content_x(), foot_y(), 140, 36, ui::l("上一步", "Back"));
    primary(w, ui::content_x() + ui::content_w() - 176, ui::l("开始安装", "Start installation"), confirmed);
    footer_hint(w, ui::l("勾选确认后才能开始", "Tick the box before starting"));
}

fn phase_name(phase: u8) -> &'static str {
    match phase {
        install::PHASE_TABLE => ui::l("写入分区表", "Writing partition table"),
        install::PHASE_ESP => ui::l("写入引导分区", "Writing boot partition"),
        install::PHASE_SYSTEM => ui::l("写入系统分区", "Writing system partition"),
        install::PHASE_VERIFY => ui::l("校验完整性树", "Verifying integrity tree"),
        install::PHASE_DONE => ui::l("安装完成", "Installation complete"),
        _ => ui::l("准备中", "Preparing"),
    }
}

fn draw_progress(w: &mut wm::Win, prog: &install::Progress) {
    header(w, ui::l("正在安装", "Installing"),
           ui::l("请勿关闭电源或拔出目标磁盘。",
                 "Do not power off or unplug the target disk."));

    let phases = [install::PHASE_TABLE, install::PHASE_ESP, install::PHASE_SYSTEM, install::PHASE_VERIFY];
    let labels = [
        ui::l("分区表", "Partition table"),
        ui::l("引导分区", "Boot partition"),
        ui::l("系统分区", "System partition"),
        ui::l("完整性校验", "Integrity check"),
    ];
    let cur = prog.phase;
    let mut i = 0usize;
    while i < 4 {
        let y = 100 + i as i16 * ui::px(40);
        let done = cur > phases[i] || cur == install::PHASE_DONE;
        let active = cur == phases[i];

        step_mark(w, ui::content_x(), y, done, active);
        w.text(ui::content_x() + 34, y + 2,
               if done || active { ui::text() } else { ui::dim() }, labels[i]);
        if active {
            w.text(ui::content_x() + 160, y + 2, ui::dim(), phase_name(cur));
        }
        i += 1;
    }

    /* The panel and the bar inside it are design lengths like everything
     * else on this page. The caption was already scaled while the panel and
     * the bar were not: at 1.12x the caption landed on the bar and the
     * "written" row fell past the panel's bottom edge. */
    let panel_x = ui::content_x();
    let panel_y = ui::px(286);
    let panel_h = ui::px(130);

    ui::card(w, panel_x, panel_y, ui::content_w(), panel_h);
    w.text(panel_x + ui::px(20), ui::px(306), ui::dim(), ui::l("总进度", "Overall progress"));
    let pw = ui::content_w() - ui::px(120);
    ui::progress(w, panel_x + ui::px(20), ui::px(336), pw, prog.permille);

    let mut done = [0u8; 24];
    let mut total = [0u8; 24];
    let d = fmt_mib(u64::from(prog.done_kb) * 2, &mut done);
    let t = fmt_mib(u64::from(prog.total_kb) * 2, &mut total);
    w.text(panel_x + ui::px(20), ui::px(366), ui::dim(), ui::l("已写入", "Written"));
    w.text(panel_x + ui::px(80), ui::px(366), ui::text(), d);
    w.text(panel_x + ui::px(190), ui::px(366), ui::dim(), ui::l("共", "of"));
    w.text(panel_x + ui::px(220), ui::px(366), ui::text(), t);

    w.text(ui::content_x(), ui::px(448), ui::dim(),
           if cur <= install::PHASE_TABLE {
               ui::l("写入分区表前可以取消", "You can cancel before the partition table is written")
           } else {
               ui::l("分区表已写入，无法取消；完成后可重启",
                     "The partition table is written; cancelling is no longer possible. Reboot when done.")
           });

    if cur <= install::PHASE_TABLE {
        ui::ghost(w, ui::content_x(), foot_y(), 140, 36, ui::l("取消", "Cancel"));
    }
}

fn draw_done(w: &mut wm::Win) {
    header(w, ui::l("安装完成", "Installation complete"),
           ui::l("系统已写入目标磁盘。", "The system is on the target disk."));

    /* The disc already moved with the layout; the tick inside it and the
     * panel below were still drawn at design coordinates, so the tick sat in
     * the top third of the disc and the panel's last line hung off its
     * border. */
    let mark_y = ui::px(108);
    let mark_x = ui::content_x();

    w.round_fill(mark_x, mark_y, ui::px(64), ui::px(64), ui::px(32) as u8, ui::accent());
    /* A tick built as two staircases that overlap: the shape vocabulary has
     * no diagonal, and bars that step further than they are wide come out as
     * a row of dots - reading as a "V", never as a check. */
    let mut k = 0i16;
    while k < 6 {
        w.shape(wm::OP_HLINE, mark_x + ui::px(16 + 2 * k), mark_y + ui::px(26 + 2 * k),
                ui::px(5), ui::px(4), ui::on_accent());
        k += 1;
    }
    while k < 17 {
        w.shape(wm::OP_HLINE, mark_x + ui::px(16 + 2 * k), mark_y + ui::px(50 - 2 * k),
                ui::px(5), ui::px(4), ui::on_accent());
        k += 1;
    }
    w.text_big(mark_x + ui::px(88), ui::px(106), ui::text(), ui::l("系统已就绪", "System ready"));
    w.text(mark_x + ui::px(88), ui::px(146), ui::dim(),
           ui::l("重启后从新磁盘启动，进入首次设置。",
                 "Reboot from the new disk to finish first-time setup."));

    let panel_y = ui::px(206);

    ui::card(w, ui::content_x(), panel_y, ui::content_w(), ui::px(168));
    w.text(ui::content_x() + ui::px(20), ui::px(226), ui::text(), ui::l("完成前请确认", "Before you finish"));
    w.text(ui::content_x() + ui::px(20), ui::px(256), ui::dim(),
           ui::l("UEFI 启动顺序中包含新磁盘的 EFI 分区",
                 "The UEFI boot order includes the new disk's EFI partition"));
    w.text(ui::content_x() + ui::px(20), ui::px(282), ui::dim(),
           ui::l("關機後移除安裝媒體，再從新磁碟啟動。",
                 "Select the new disk in UEFI and remove the installer after startup."));
    w.text(ui::content_x() + ui::px(20), ui::px(308), ui::dim(),
           ui::l("首次启动会要求创建本地账户",
                 "The first boot asks you to create a local account"));
    ui::divider(w, ui::content_x() + ui::px(20), ui::px(336), ui::content_w() - ui::px(40));
    w.text(ui::content_x() + ui::px(20), ui::px(348), ui::good(),
           ui::l("完整性树校验通过", "Integrity tree verified"));

    ui::button(w, ui::content_x() + ui::content_w() - 176, foot_y(), 176, 36,
               ui::l("立即重启", "Restart now"), ui::accent());
    ui::ghost(w, ui::content_x(), foot_y(), 140, 36, ui::l("关机", "Shut down"));
}

fn draw_fail(w: &mut wm::Win, err: u8) {
    let rejected = err == install::ERR_ARG;
    header(w, ui::l("安装未完成", "Installation incomplete"), if rejected {
        ui::l("未開始寫入。請確認目標磁碟與分割配置。", "No writes started. Check the disk and layout.")
    } else {
        ui::l("目标磁盘可能已经不再是可以启动的系统盘。",
              "The target disk may no longer be a bootable system disk.")
    });

    w.round_fill(ui::content_x(), ui::px(108), 64, 64, 32, ui::danger());
    w.text_big(ui::content_x() + 88, 112, ui::text(), if rejected {
        ui::l("無法開始安裝", "Cannot start installation")
    } else {
        ui::l("写入中断", "Writing stopped")
    });
    let mut message = ui::Buf::new();
    message.s(install::error_text(err)).s(" (").num(u32::from(err)).s(")");
    w.text(ui::content_x() + 88, ui::px(144), ui::dim(), message.str());

    ui::card(w, ui::content_x(), ui::px(206), ui::content_w(), ui::px(150));
    w.text(ui::content_x() + 20, ui::px(226), ui::text(), ui::l("建议", "What to try"));
    w.text(ui::content_x() + 20, ui::px(256), ui::dim(),
           ui::l("检查磁盘连接与容量后重试",
                 "Check the disk connection and capacity, then retry"));
    w.text(ui::content_x() + 20, ui::px(282), ui::dim(),
           ui::l("若有需保留的資料，先停止寫入並備份",
                 "If you need data on this disk, stop and back it up first."));
    w.text(ui::content_x() + 20, ui::px(308), ui::dim(),
           ui::l("安装失败不会影响正在运行的实时系统",
                 "A failed install does not affect the running live system"));

    ui::ghost(w, ui::content_x(), foot_y(), 140, 36, ui::l("返回", "Back"));
    ui::button(w, ui::content_x() + ui::content_w() - 176, foot_y(), 176, 36,
               ui::l("重试", "Retry"), ui::accent());
}

fn draw(app: &mut App) {
    let page = app.page;

    {
        let w = &mut app.win;

        w.clear();
        w.fill(0, ui::px(0), ui::cw(), ui::ch(), ui::bg());
        sidebar(w, page);
    }

    let sel = app.sel;
    let disk = if sel < app.n_disks { Some(app.disks[sel]) } else { None };

    match page {
        Page::Language => draw_language(&mut app.win),
        Page::License => draw_license(&mut app.win, app.accepted, app.terms_scroll),
        Page::Disk => draw_disks(&mut app.win, &app.disks[..app.n_disks], sel),
        Page::Plan => draw_plan(&mut app.win, disk, &app.plan,
                                app.n_plan, app.plan_sel),
        Page::Confirm => draw_confirm(&mut app.win, disk, app.confirmed),
        Page::Progress => draw_progress(&mut app.win, &app.prog),
        Page::Done => draw_done(&mut app.win),
        Page::Fail => draw_fail(&mut app.win, app.prog.err),
    }
    app.menu.draw(&mut app.win);
    app.win.invalidate();
}

fn begin_install(app: &mut App) {
    if app.n_disks == 0 || app.sel >= app.n_disks || app.disks[app.sel].eligible == 0 {
        return;
    }
    if !app.confirmed || !app.accepted || !valid_layout(&app.plan[..app.n_plan]) {
        return;
    }
    let selected = app.disks[app.sel];
    if !install::disk(app.slot[app.sel]).is_some_and(|current| {
        current.eligible != 0 && current.name == selected.name &&
        current.sectors == selected.sectors && current.block_size == selected.block_size &&
        current.flags == selected.flags
    }) {
        app.page = Page::Disk;
        scan(app);
        return;
    }
    if !install::set_language(lang::get()) || !install::set_terms_accepted(app.accepted) ||
       !install::set_plan(&app.plan[..app.n_plan]) {
        app.page = Page::Fail;
        app.prog.err = install::ERR_ARG;
        return;
    }
    if install::begin(app.slot[app.sel], FS_NOVUS) {
        app.started = true;
        app.page = Page::Progress;
        app.prog = install::Progress::new();
    } else {
        app.page = Page::Fail;
        app.prog.err = install::ERR_ARG;
    }
}

/// The primary action of the current page. Mouse click and Enter share it,
/// so the keyboard path can never diverge from the button.
fn advance(app: &mut App) {
    match app.page {
        Page::Language => app.page = Page::License,
        Page::License => {
            if app.accepted {
                app.page = Page::Disk;
                scan(app);
            }
        }
        Page::Disk => {
            if !app.disks[..app.n_disks].iter().any(|d| d.eligible != 0) {
                scan(app);
            } else if app.n_disks > app.sel && app.disks[app.sel].eligible != 0 {
                let (plan, n) = plan_default(app.disks[app.sel].sectors);
                app.plan = plan;
                app.n_plan = n;
                app.plan_sel = 1;
                app.page = Page::Plan;
            }
        }
        Page::Plan => {
            if !valid_layout(&app.plan[..app.n_plan]) {
                return;
            }
            plan_normalize(app);
            app.page = Page::Confirm;
            app.confirmed = false;
        }
        Page::Confirm => begin_install(app),
        Page::Done => {
            let _ = sys::reboot();
        }
        Page::Fail => {
            install::reset();
            app.confirmed = false;
            app.started = false;
            app.page = Page::Disk;
            scan(app);
        }
        Page::Progress => {}
    }
}

fn go_back(app: &mut App) {
    match app.page {
        Page::License => app.page = Page::Language,
        Page::Disk => app.page = Page::License,
        Page::Plan => app.page = Page::Disk,
        Page::Confirm => app.page = Page::Plan,
        Page::Fail => {
            install::reset();
            app.page = Page::Disk;
            scan(app);
        }
        _ => {}
    }
}

fn setup_menu(app: &mut App, x: i32, y: i32) {
    app.menu.set(&[
        ui::MenuItem::new(ui::l("下一步", "Next"), 1, 0),
        ui::MenuItem::new(ui::l("上一步", "Back"), 2, 0),
        ui::MenuItem::new(ui::l("重新扫描磁盘", "Rescan disks"), 3, 0),
        ui::MenuItem::new("", 0, ui::MENU_SEPARATOR),
        ui::MenuItem::new(ui::l("中止安装", "Abort"), 4, ui::MENU_DANGER),
    ]);
    app.menu.open(x, y, ui::cw(), ui::ch());
}

fn setup_action(app: &mut App, action: u16) {
    match action {
        1 => advance(app),
        2 => go_back(app),
        3 if matches!(app.page, Page::Disk | Page::Plan | Page::Confirm) => {
            app.page = Page::Disk;
            scan(app);
        }
        4 if app.started && install::abort() => {
            app.started = false;
            install::reset();
            app.page = Page::Disk;
            scan(app);
        }
        _ => {}
    }
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] setup wizard up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let sys_port = ipc::lookup(sinfo::PORT_NAME).unwrap_or(0);
    let (wx, wy, cw, ch) = ui::window_size(sys_port, 900, 600);
    let Some(win) = wm::Win::create(wm_port, wx as i32, wy as i32, (cw + 2) as i32,
                                    ch as i32 + wm::FRAME_H, "安装 Novus OS")
    else { sys::exit(2) };
    ui::set_layout(cw, ch, 900, 600);

    if sys_port != 0 {
        ui::init(sys_port);
    }

    let mut app = App {
        win,
        page: Page::Language,
        disks: [install::Disk {
            name: [0; 12],
            sectors: 0,
            block_size: 0,
            flags: 0,
            eligible: 0,
            reason: 0,
            pad: 0,
        }; MAX_DISKS],
        slot: [0; MAX_DISKS],
        n_disks: 0,
        sel: 0,
        confirmed: false,
        accepted: false,
        terms_scroll: 0,
        plan: [install::Part::new(0, 0, 0, 0, ""); PLAN_MAX],
        n_plan: 0,
        plan_sel: 0,
        started: false,
        prog: install::Progress::new(),
        sys_port,
        frame: 0,
        menu: ui::Menu::new(),
    };
    scan(&mut app);
    draw(&mut app);

    loop {
        while let Some(ev) = app.win.next_event() {
            match ev {
                wm::Ev::Mouse(m)
                    if app.menu.is_open() && m.kind == wm::MOUSE_MOVE =>
                {
                    app.menu.motion(m.x, m.y);
                    draw(&mut app);
                }
                wm::Ev::Mouse(m)
                    if app.menu.is_open()
                        && m.kind == wm::MOUSE_DOWN
                        && m.button == wm::BUTTON_RIGHT =>
                {
                    setup_menu(&mut app, m.x, m.y);
                    draw(&mut app);
                }
                wm::Ev::Mouse(m)
                    if app.menu.is_open()
                        && m.kind == wm::MOUSE_DOWN
                        && m.button == wm::BUTTON_LEFT =>
                {
                    if let Some(action) = app.menu.click(m.x, m.y) {
                        setup_action(&mut app, action);
                    } else {
                        app.menu.close();
                    }
                    draw(&mut app);
                }
                wm::Ev::Mouse(m)
                    if m.kind == wm::MOUSE_DOWN && m.button == wm::BUTTON_RIGHT =>
                {
                    setup_menu(&mut app, m.x, m.y);
                    draw(&mut app);
                }
                wm::Ev::Key(key, _mods)
                    if key == wm::KEY_ESC && app.menu.is_open() =>
                {
                    app.menu.close();
                    draw(&mut app);
                }
                wm::Ev::Mouse(m)
                    if !app.menu.is_open()
                        && m.kind == wm::MOUSE_WHEEL
                        && app.page == Page::License =>
                {
                    let lines = terms_text::lines(lang::get()).len();
                    let max = lines.saturating_sub(TERMS_VISIBLE);
                    let step = 3usize;
                    app.terms_scroll = if m.wheel > 0 {
                        app.terms_scroll.saturating_sub(step).min(max)
                    } else {
                        app.terms_scroll.saturating_add(step).min(max)
                    };
                    draw(&mut app);
                }
                wm::Ev::Mouse(m)
                    if !app.menu.is_open()
                        && m.kind == wm::MOUSE_DOWN
                        && m.button == wm::BUTTON_LEFT =>
                {
                    let x = m.x as i16;
                    let y = m.y as i16;
                    let page = app.page;

                    match page {
                        Page::Language => {
                            let mut i = 0usize;
                            while i < lang::pack_count() {
                                if ui::inside(language_button(i), m.x, m.y) {
                                    choose_language(&mut app, i as u32);
                                }
                                i += 1;
                            }
                            if primary_hit(x, y) {
                                advance(&mut app);
                            }
                        }
                        Page::License => {
                            if y >= foot_y() {
                                if primary_hit(x, y) {
                                    advance(&mut app);
                                } else if x < ui::content_x() + 160 {
                                    go_back(&mut app);
                                }
                            } else if x >= ui::content_x() + 20 && x < ui::content_x() + 42 &&
                                      y >= ui::px(416) && y < ui::px(416) + 22 {
                                app.accepted = !app.accepted;
                            }
                        }
                        Page::Disk => {
                            if primary_hit(x, y) {
                                advance(&mut app);
                            } else if ui::inside(disk_pager(false), m.x, m.y) {
                                turn_disk_page(&mut app, false);
                            } else if ui::inside(disk_pager(true), m.x, m.y) {
                                turn_disk_page(&mut app, true);
                            } else {
                                for (row, i) in disk_page(app.sel, app.n_disks).enumerate() {
                                    if ui::inside(disk_row(row), m.x, m.y) {
                                        app.sel = i;
                                        break;
                                    }
                                }
                            }
                        }
                        Page::Plan => {
                            let mut r = 0usize;
                            while r < app.n_plan {
                                let ry = ui::px(316) + r as i16 * ui::px(24);
                                if x >= ui::content_x()
                                    && x < ui::content_x() + ui::content_w()
                                    && y >= ry - ui::px(4)
                                    && y < ry + ui::px(18)
                                {
                                    app.plan_sel = r;
                                }
                                r += 1;
                            }
                            let mut i = 0usize;
                            while i <= FS_NTFS as usize {
                                let bx = ui::content_x() + ui::px(20) + i as i16 * ui::px(190);
                                if x >= bx && x < bx + ui::px(178) &&
                                   y >= ui::px(144) && y < ui::px(186) {
                                    if let Some(part) = selected_data(&mut app) {
                                        part.fs = i as u8;
                                    }
                                }
                                i += 1;
                            }
                            if primary_hit(x, y) {
                                advance(&mut app);
                            }
                        }
                        Page::Confirm => {
                            if y >= foot_y() {
                                if primary_hit(x, y) {
                                    advance(&mut app);
                                } else if x < ui::content_x() + 160 {
                                    go_back(&mut app);
                                }
                            } else if x >= ui::content_x() + 20 && x < ui::content_x() + 42 &&
                                      y >= ui::px(388) && y < ui::px(388) + 26 {
                                app.confirmed = !app.confirmed;
                            }
                        }
                        Page::Progress => {
                            if app.prog.phase <= install::PHASE_TABLE &&
                               y >= foot_y() && x < ui::content_x() + 160 {
                                if install::abort() {
                                    app.started = false;
                                    install::reset();
                                    app.page = Page::Disk;
                                    scan(&mut app);
                                }
                            }
                        }
                        Page::Done => {
                            if y >= foot_y() {
                                if primary_hit(x, y) {
                                    let _ = sys::reboot();
                                } else if x < ui::content_x() + 160 {
                                    let _ = sys::power_off();
                                }
                            }
                        }
                        Page::Fail => {
                            if y >= foot_y() {
                                if primary_hit(x, y) {
                                    advance(&mut app);
                                } else if x < ui::content_x() + 160 {
                                    go_back(&mut app);
                                }
                            }
                        }
                    }
                    draw(&mut app);
                }
                wm::Ev::Key(key, _mods)
                    if app.page == Page::License && key != wm::KEY_ENTER && key != wm::KEY_ESC =>
                {
                    let lines = terms_text::lines(lang::get()).len();
                    let max = lines.saturating_sub(TERMS_VISIBLE);
                    match key {
                        wm::KEY_UP => app.terms_scroll = app.terms_scroll.saturating_sub(1).min(max),
                        wm::KEY_DOWN => app.terms_scroll = app.terms_scroll.saturating_add(1).min(max),
                        wm::KEY_PGUP => app.terms_scroll = app.terms_scroll.saturating_sub(TERMS_VISIBLE).min(max),
                        wm::KEY_PGDN => app.terms_scroll = app.terms_scroll.saturating_add(TERMS_VISIBLE).min(max),
                        wm::KEY_HOME => app.terms_scroll = 0,
                        wm::KEY_END => app.terms_scroll = max,
                        0x20 => app.accepted = !app.accepted,
                        _ => {}
                    }
                    draw(&mut app);
                }
                wm::Ev::Key(key, _mods) => {
                    if app.page == Page::Plan {
                        let handled = match key {
                            wm::KEY_UP => {
                                if app.plan_sel > 0 {
                                    app.plan_sel -= 1;
                                }
                                true
                            }
                            wm::KEY_DOWN => {
                                if app.plan_sel + 1 < app.n_plan {
                                    app.plan_sel += 1;
                                }
                                true
                            }
                            wm::KEY_LEFT => {
                                plan_resize(&mut app, -128);
                                true
                            }
                            wm::KEY_RIGHT => {
                                plan_resize(&mut app, 128);
                                true
                            }
                            0x6E | 0x4E => {
                                plan_toggle_fs(&mut app);
                                true
                            }
                            0x61 | 0x41 => {
                                plan_add_data(&mut app);
                                true
                            }
                            0x78 | 0x58 => {
                                plan_remove_data(&mut app);
                                true
                            }
                            _ => false,
                        };
                        if handled {
                            draw(&mut app);
                            continue;
                        }
                    }
                    match key {
                        wm::KEY_ESC => go_back(&mut app),
                        wm::KEY_ENTER => advance(&mut app),
                        wm::KEY_LEFT if app.page == Page::Language => {
                            let n = lang::pack_count() as u32;
                            if n > 0 {
                                choose_language(&mut app, (lang::get() + n - 1) % n);
                            }
                        }
                        wm::KEY_RIGHT if app.page == Page::Language => {
                            let n = lang::pack_count() as u32;
                            if n > 0 {
                                choose_language(&mut app, (lang::get() + 1) % n);
                            }
                        }
                        wm::KEY_UP if app.page == Page::Language => {
                            let n = lang::pack_count() as u32;
                            if n > 0 {
                                choose_language(&mut app, (lang::get() + n - 1) % n);
                            }
                        }
                        wm::KEY_DOWN if app.page == Page::Language => {
                            let n = lang::pack_count() as u32;
                            if n > 0 {
                                choose_language(&mut app, (lang::get() + 1) % n);
                            }
                        }
                        0x20 => {
                            if app.page == Page::Confirm {
                                app.confirmed = !app.confirmed;
                            }
                        }
                        wm::KEY_UP if app.page == Page::Disk => {
                            app.sel = app.sel.saturating_sub(1);
                        }
                        wm::KEY_DOWN if app.page == Page::Disk && app.sel + 1 < app.n_disks => {
                            app.sel += 1;
                        }
                        wm::KEY_PGUP if app.page == Page::Disk => turn_disk_page(&mut app, false),
                        wm::KEY_PGDN if app.page == Page::Disk => turn_disk_page(&mut app, true),
                        _ => {}
                    }
                    draw(&mut app);
                }
                wm::Ev::Close => {
                    /* The installer is the session's only window: closing it
                     * would leave a live desktop with no way to install. */
                }
                wm::Ev::Resize(w, h) => {
                    if ui::adopt_client_size(w as i16, h as i16) {
                        draw(&mut app);
                    }
                }
                _ => {}
            }
        }

        if app.started {
            let (phase, p) = install::step();

            app.prog = p;
            app.frame = app.frame.wrapping_add(1);
            if phase == install::PHASE_DONE as i64 {
                app.started = false;
                app.page = Page::Done;
                draw(&mut app);
            } else if phase == install::PHASE_FAIL as i64 {
                app.started = false;
                app.page = Page::Fail;
                draw(&mut app);
            } else if app.frame % 6 == 0 {
                draw(&mut app);
            }
        }

        if app.sys_port != 0 && ui::poll(app.sys_port) {
            draw(&mut app);
        }
        /* B-39: this loop used to yield_now() every pass, i.e. spin at ring3
         * speed with nothing to do. While the installer is actually running
         * `install::step()` is the work and must not be throttled, so only
         * rest when no step is in flight. */
        if !app.started {
            sys::sleep_ticks(1);
        }
    }
}
