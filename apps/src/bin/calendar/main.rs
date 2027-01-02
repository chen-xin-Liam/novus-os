//! Novus OS - 时区日历（时区时钟 + 农历 + 假日 + 日程提醒 + 闹钟）。
//!
//! 数据与规则全部来自 `novus_apps::calendar_core`；本文件只负责绘制和输入。
//! 日程/闹钟保存在 `/Novus/var/calendar/{events,alarms}.tsv`，无堆分配。
//! 三个页签：月历（农历/假日/日程点）、日程（提醒）、闹钟（周期闹钟）。

#![no_std]
#![no_main]

use novus_apps::{calendar_core as cal, fs, ipc, sinfo, sys, ui, wm};

const CW: i16 = 780;
const CH: i16 = 540;

const TAB_MONTH: u8 = 0;
const TAB_EVENTS: u8 = 1;
const TAB_ALARMS: u8 = 2;
const TABS: [(&str, u8); 3] = [
    ("月历", TAB_MONTH), ("日程", TAB_EVENTS), ("闹钟", TAB_ALARMS),
];

const PATH_EVENTS: &str = "/Novus/var/calendar/events.tsv";
const PATH_ALARMS: &str = "/Novus/var/calendar/alarms.tsv";

const GRID_X: i16 = 16;
const GRID_Y: i16 = 142;
const CELL_W: i16 = 72;
const CELL_H: i16 = 56;
const RIGHT_X: i16 = 536;
const RIGHT_W: i16 = 228;
const PANEL_Y: i16 = 118;
const PANEL_H: i16 = 354;
const LIST_X: i16 = 16;
const LIST_W: i16 = 430;
const LIST_ROW_H: i16 = 38;
const ALARM_ROW_H: i16 = 46;
const EV_VISIBLE: usize = 8;
const AL_VISIBLE: usize = 7;
const DETAIL_X: i16 = 462;
const DETAIL_W: i16 = 302;

const BTN_Y: i16 = 484;
const BTN_H: i16 = 28;
const RING_X: i16 = 150;
const RING_Y: i16 = 150;
const RING_W: i16 = 480;
const RING_H: i16 = 220;
const RING_DISMISS: (i16, i16, i16, i16) = (RING_X + 24, RING_Y + 166, 190, 34);
const RING_SNOOZE: (i16, i16, i16, i16) = (RING_X + 236, RING_Y + 166, 220, 34);

const RING_EVENT: u8 = 0;
const RING_ALARM: u8 = 1;

const EVENT_FIELDS: u8 = 5; /* title, date, hour, minute, remind */
const ALARM_FIELDS: u8 = 4; /* hour, minute, label, repeat */

#[derive(Clone, Copy)]
struct EventDraft {
    edit_idx: i32,
    title: [u8; cal::TITLE_MAX],
    title_len: usize,
    date: cal::Date,
    hour: u8,
    minute: u8,
    remind: u16,
    focus: u8,
}

#[derive(Clone, Copy)]
struct AlarmDraft {
    edit_idx: i32,
    hour: u8,
    minute: u8,
    weekdays: u8,
    enabled: bool,
    label: [u8; cal::LABEL_MAX],
    label_len: usize,
    focus: u8,
}

#[derive(Clone, Copy)]
struct Ring {
    kind: u8,
    idx: usize,
    title: [u8; cal::TITLE_MAX],
    title_len: usize,
    sub: [u8; 64],
    sub_len: usize,
}

struct State {
    tab: u8,
    zone_idx: usize,
    sel: cal::Date,
    today: cal::Date,
    now_utc: i64,
    rtc_ok: bool,
    events: [cal::Event; cal::MAX_EVENTS],
    event_count: usize,
    ev_sel: usize,
    ev_scroll: usize,
    alarms: [cal::Alarm; cal::MAX_ALARMS],
    alarm_count: usize,
    alarm_sel: usize,
    alarm_scroll: usize,
    event_draft: Option<EventDraft>,
    alarm_draft: Option<AlarmDraft>,
    ring: Option<Ring>,
    last_keys: [i64; cal::MAX_ALARMS],
    snooze_until: [i64; cal::MAX_ALARMS],
    status: [u8; 80],
    status_len: usize,
}

impl State {
    fn new(now_utc: i64, rtc_ok: bool, zone_idx: usize) -> State {
        let today = cal::zoned_time(now_utc, cal::zone_at(zone_idx)).date;
        State {
            tab: TAB_MONTH,
            zone_idx,
            sel: today,
            today,
            now_utc,
            rtc_ok,
            events: [cal::Event::default(); cal::MAX_EVENTS],
            event_count: 0,
            ev_sel: 0,
            ev_scroll: 0,
            alarms: [cal::Alarm::default(); cal::MAX_ALARMS],
            alarm_count: 0,
            alarm_sel: 0,
            alarm_scroll: 0,
            event_draft: None,
            alarm_draft: None,
            ring: None,
            last_keys: [0i64; cal::MAX_ALARMS],
            snooze_until: [0i64; cal::MAX_ALARMS],
            status: [0u8; 80],
            status_len: 0,
        }
    }

    fn status_str(&self) -> &str {
        core::str::from_utf8(&self.status[..self.status_len]).unwrap_or("")
    }
}

fn set_status(st: &mut State, msg: &str) {
    st.status = [0u8; 80];
    let mut n = 0usize;
    for ch in msg.chars() {
        if ch.is_control() {
            continue;
        }
        let mut enc = [0u8; 4];
        let bytes = ch.encode_utf8(&mut enc).as_bytes();
        if n + bytes.len() > st.status.len() {
            break;
        }
        st.status[n..n + bytes.len()].copy_from_slice(bytes);
        n += bytes.len();
    }
    st.status_len = n;
}

fn clip_chars(s: &str, max_chars: usize) -> &str {
    let mut count = 0usize;
    for (i, _) in s.char_indices() {
        if count >= max_chars {
            return &s[..i];
        }
        count += 1;
    }
    s
}

fn copy_to(dst: &mut [u8], len: &mut usize, src: &str, max_chars: usize) {
    *len = 0;
    for ch in clip_chars(src, max_chars).chars() {
        let mut enc = [0u8; 4];
        let bytes = ch.encode_utf8(&mut enc).as_bytes();
        if *len + bytes.len() > dst.len() {
            break;
        }
        dst[*len..*len + bytes.len()].copy_from_slice(bytes);
        *len += bytes.len();
    }
}

fn current_utc() -> (i64, bool) {
    let Some(t) = sys::localtime() else {
        /* Deterministic fallback so the calendar still opens without an RTC. */
        return (cal::unix_from_civil(cal::CivilTime {
            year: 2026, month: 1, day: 1, hour: 12, minute: 0, second: 0,
        }), false);
    };
    let tz = sys::tz_hours().unwrap_or(0);
    let naive = cal::unix_from_civil(cal::CivilTime {
        year: t.year as i32,
        month: t.month,
        day: t.day,
        hour: t.hour,
        minute: t.minute,
        second: t.second,
    });
    (naive - tz * 3600, true)
}

fn current_tab_rect(i: usize) -> (i16, i16, i16, i16) {
    (16 + i as i16 * 100, 80, 92, 28)
}

fn bottom_rect(i: usize) -> (i16, i16, i16, i16) {
    (16 + i as i16 * 100, BTN_Y, 92, BTN_H)
}

fn event_field_rect(focus: u8) -> (i16, i16, i16, i16) {
    let y = match focus {
        0 => 156,
        1 => 212,
        2 => 252,
        3 => 288,
        4 => 324,
        _ => 156,
    };
    (DETAIL_X + 12, y, DETAIL_W - 24, if focus == 0 { 44 } else { 28 })
}

fn alarm_field_rect(focus: u8) -> (i16, i16, i16, i16) {
    let y = match focus {
        0 => 170,
        1 => 210,
        2 => 250,
        3 => 306,
        _ => 170,
    };
    (DETAIL_X + 12, y, DETAIL_W - 24, if focus == 2 { 42 } else { 28 })
}

/* ------------------------------------------------------------------ */
/* Persistence                                                        */
/* ------------------------------------------------------------------ */

fn ensure_dirs() {
    let _ = fs::mkdir("/Novus");
    let _ = fs::mkdir("/Novus/var");
    let _ = fs::mkdir("/Novus/var/calendar");
}

fn read_file(path: &str, buf: &mut [u8]) -> usize {
    let Some(fd) = fs::open(path, false) else { return 0 };
    let mut total = 0usize;
    while total < buf.len() {
        let n = fs::read(fd, &mut buf[total..]);
        if n <= 0 {
            break;
        }
        total += n as usize;
    }
    fs::close(fd);
    total
}

fn write_file(path: &str, data: &[u8]) -> bool {
    ensure_dirs();
    let Some(fd) = fs::open_flags(path, fs::CREATE | fs::TRUNC) else {
        return false;
    };
    let ok = fs::write_all(fd, data);
    fs::close(fd);
    ok
}

fn persist_events(st: &State) -> bool {
    let mut buf = [0u8; 4096];
    match cal::encode_events(&st.events[..st.event_count], &mut buf) {
        Some(n) => write_file(PATH_EVENTS, &buf[..n]),
        None => false,
    }
}

fn persist_alarms(st: &State) -> bool {
    let mut buf = [0u8; 4096];
    match cal::encode_alarms(&st.alarms[..st.alarm_count], &mut buf) {
        Some(n) => write_file(PATH_ALARMS, &buf[..n]),
        None => false,
    }
}

fn load_all(st: &mut State) {
    let mut buf = [0u8; 4096];
    let n = read_file(PATH_EVENTS, &mut buf);
    if n > 0 {
        let mut tmp = [cal::Event::default(); cal::MAX_EVENTS];
        let count = cal::decode_events(&buf[..n], &mut tmp);
        st.events = tmp;
        st.event_count = count;
        sort_events(st);
    }
    let n2 = read_file(PATH_ALARMS, &mut buf);
    if n2 > 0 {
        let mut tmp2 = [cal::Alarm::default(); cal::MAX_ALARMS];
        let count2 = cal::decode_alarms(&buf[..n2], &mut tmp2);
        st.alarms = tmp2;
        st.alarm_count = count2;
        sort_alarms(st);
    }
}

fn sort_events(st: &mut State) {
    let mut i = 1usize;
    while i < st.event_count {
        let mut j = i;
        while j > 0 && st.events[j].due_utc < st.events[j - 1].due_utc {
            let tmp = st.events[j];
            st.events[j] = st.events[j - 1];
            st.events[j - 1] = tmp;
            j -= 1;
        }
        i += 1;
    }
}

fn sort_alarms(st: &mut State) {
    let mut i = 1usize;
    while i < st.alarm_count {
        let mut j = i;
        while j > 0 {
            let a = &st.alarms[j];
            let b = &st.alarms[j - 1];
            if a.hour as u16 * 60 + a.minute as u16 >= b.hour as u16 * 60 + b.minute as u16 {
                break;
            }
            let tmp = st.alarms[j];
            st.alarms[j] = st.alarms[j - 1];
            st.alarms[j - 1] = tmp;
            j -= 1;
        }
        i += 1;
    }
}

fn keep_visible(sel: usize, scroll: &mut usize, visible: usize, count: usize) {
    if count == 0 {
        *scroll = 0;
        return;
    }
    if sel < *scroll {
        *scroll = sel;
    } else if sel >= *scroll + visible {
        *scroll = sel + 1 - visible;
    }
    if *scroll + visible > count {
        *scroll = count.saturating_sub(visible);
    }
}

/* ------------------------------------------------------------------ */
/* Draft editing                                                      */
/* ------------------------------------------------------------------ */

fn open_event_new(st: &mut State) {
    st.alarm_draft = None;
    let d = EventDraft {
        edit_idx: -1,
        title: [0u8; cal::TITLE_MAX],
        title_len: 0,
        date: st.sel,
        hour: 9,
        minute: 0,
        remind: 15,
        focus: 0,
    };
    st.tab = TAB_EVENTS;
    st.event_draft = Some(d);
    set_status(st, "新建日程：输入标题，Tab/↑↓ 换字段，Enter 保存");
}

fn open_event_edit(st: &mut State) {
    if st.event_count == 0 || st.ev_sel >= st.event_count {
        open_event_new(st);
        return;
    }
    st.alarm_draft = None;
    let zone = cal::zone_at(st.zone_idx);
    let ev = st.events[st.ev_sel];
    let zt = cal::zoned_time(ev.due_utc, zone);
    let mut d = EventDraft {
        edit_idx: st.ev_sel as i32,
        title: [0u8; cal::TITLE_MAX],
        title_len: ev.title_bytes().len(),
        date: zt.date,
        hour: zt.hour,
        minute: zt.minute,
        remind: ev.remind_before,
        focus: 0,
    };
    d.title[..d.title_len].copy_from_slice(ev.title_bytes());
    st.tab = TAB_EVENTS;
    st.event_draft = Some(d);
    set_status(st, "编辑日程：Tab/↑↓ 换字段，←→ 调整，Enter 保存");
}

fn open_alarm_new(st: &mut State) {
    st.event_draft = None;
    let d = AlarmDraft {
        edit_idx: -1,
        hour: 7,
        minute: 0,
        weekdays: 0x7f,
        enabled: true,
        label: [0u8; cal::LABEL_MAX],
        label_len: 0,
        focus: 0,
    };
    st.tab = TAB_ALARMS;
    st.alarm_draft = Some(d);
    set_status(st, "新建闹钟：Tab/↑↓ 换字段，←→ 调整，Enter 保存");
}

fn open_alarm_edit(st: &mut State) {
    if st.alarm_count == 0 || st.alarm_sel >= st.alarm_count {
        open_alarm_new(st);
        return;
    }
    st.event_draft = None;
    let a = st.alarms[st.alarm_sel];
    let mut d = AlarmDraft {
        edit_idx: st.alarm_sel as i32,
        hour: a.hour,
        minute: a.minute,
        weekdays: a.weekdays,
        enabled: a.enabled,
        label: [0u8; cal::LABEL_MAX],
        label_len: a.label_bytes().len(),
        focus: 0,
    };
    d.label[..d.label_len].copy_from_slice(a.label_bytes());
    st.tab = TAB_ALARMS;
    st.alarm_draft = Some(d);
    set_status(st, "编辑闹钟：Tab/↑↓ 换字段，←→ 调整，Enter 保存");
}

fn save_event_draft(st: &mut State) {
    let Some(d) = st.event_draft else { return };
    let zone = cal::zone_at(st.zone_idx);
    let due = cal::local_to_utc(d.date.year, d.date.month, d.date.day, d.hour, d.minute, 0, zone);
    let mut ev = cal::Event::new(due, d.remind);
    let title = core::str::from_utf8(&d.title[..d.title_len]).unwrap_or("");
    if title.is_empty() {
        ev.set_title("日程");
    } else {
        ev.set_title(title);
    }
    if d.edit_idx >= 0 && (d.edit_idx as usize) < st.event_count {
        st.events[d.edit_idx as usize] = ev;
    } else if st.event_count < cal::MAX_EVENTS {
        st.events[st.event_count] = ev;
        st.event_count += 1;
    } else {
        set_status(st, "日程已满（最多 32 条）");
        return;
    }
    sort_events(st);
    let mut idx = 0usize;
    while idx < st.event_count {
        if st.events[idx].due_utc == due && st.events[idx].title() == ev.title() {
            break;
        }
        idx += 1;
    }
    st.ev_sel = idx.min(st.event_count.saturating_sub(1));
    keep_visible(st.ev_sel, &mut st.ev_scroll, EV_VISIBLE, st.event_count);
    st.event_draft = None;
    let saved = persist_events(st);
    set_status(st, if saved { "日程已保存" } else { "日程已保存到内存（写入文件失败）" });
}

fn save_alarm_draft(st: &mut State) {
    let Some(d) = st.alarm_draft else { return };
    let mut a = cal::Alarm::new(d.hour, d.minute);
    a.weekdays = d.weekdays & 0x7f;
    a.enabled = d.enabled;
    let label = core::str::from_utf8(&d.label[..d.label_len]).unwrap_or("");
    if label.is_empty() {
        a.set_label("闹钟");
    } else {
        a.set_label(label);
    }
    if d.edit_idx >= 0 && (d.edit_idx as usize) < st.alarm_count {
        st.alarms[d.edit_idx as usize] = a;
    } else if st.alarm_count < cal::MAX_ALARMS {
        st.alarms[st.alarm_count] = a;
        st.alarm_count += 1;
    } else {
        set_status(st, "闹钟已满（最多 16 个）");
        return;
    }
    sort_alarms(st);
    let mut idx = 0usize;
    while idx < st.alarm_count {
        if st.alarms[idx].hour == a.hour && st.alarms[idx].minute == a.minute
            && st.alarms[idx].label() == a.label()
        {
            break;
        }
        idx += 1;
    }
    st.alarm_sel = idx.min(st.alarm_count.saturating_sub(1));
    keep_visible(st.alarm_sel, &mut st.alarm_scroll, AL_VISIBLE, st.alarm_count);
    st.alarm_draft = None;
    let saved = persist_alarms(st);
    set_status(st, if saved { "闹钟已保存" } else { "闹钟已保存到内存（写入文件失败）" });
}

fn delete_event(st: &mut State) {
    if st.event_count == 0 || st.ev_sel >= st.event_count {
        return;
    }
    let mut i = st.ev_sel;
    while i + 1 < st.event_count {
        st.events[i] = st.events[i + 1];
        i += 1;
    }
    st.event_count -= 1;
    st.ev_sel = st.ev_sel.min(st.event_count.saturating_sub(1));
    keep_visible(st.ev_sel, &mut st.ev_scroll, EV_VISIBLE, st.event_count);
    let ok = persist_events(st);
    set_status(st, if ok { "日程已删除" } else { "日程已删除（写入文件失败）" });
}

fn delete_alarm(st: &mut State) {
    if st.alarm_count == 0 || st.alarm_sel >= st.alarm_count {
        return;
    }
    let mut i = st.alarm_sel;
    while i + 1 < st.alarm_count {
        st.alarms[i] = st.alarms[i + 1];
        st.last_keys[i] = st.last_keys[i + 1];
        st.snooze_until[i] = st.snooze_until[i + 1];
        i += 1;
    }
    st.alarm_count -= 1;
    st.last_keys[st.alarm_count] = 0;
    st.snooze_until[st.alarm_count] = 0;
    st.alarm_sel = st.alarm_sel.min(st.alarm_count.saturating_sub(1));
    keep_visible(st.alarm_sel, &mut st.alarm_scroll, AL_VISIBLE, st.alarm_count);
    let ok = persist_alarms(st);
    set_status(st, if ok { "闹钟已删除" } else { "闹钟已删除（写入文件失败）" });
}

fn append_draft_text(buf: &mut [u8], len: &mut usize, key: u32, max_bytes: usize) {
    if key < 0x20 || key > 0x10FFFF {
        return;
    }
    let Some(ch) = core::char::from_u32(key) else { return };
    if ch.is_control() {
        return;
    }
    let mut enc = [0u8; 4];
    let bytes = ch.encode_utf8(&mut enc).as_bytes();
    if *len + bytes.len() > max_bytes {
        return;
    }
    buf[*len..*len + bytes.len()].copy_from_slice(bytes);
    *len += bytes.len();
}

fn backspace_draft_text(buf: &mut [u8], len: &mut usize) {
    if *len == 0 {
        return;
    }
    let mut i = *len - 1;
    while i > 0 && buf[i] & 0xC0 == 0x80 {
        i -= 1;
    }
    let mut j = i;
    while j < *len {
        buf[j] = 0;
        j += 1;
    }
    *len = i;
}

/* ------------------------------------------------------------------ */
/* Ringing reminders and alarms                                       */
/* ------------------------------------------------------------------ */

fn ring_event(st: &mut State, idx: usize, now_utc: i64) {
    let ev = st.events[idx];
    let zone = cal::zone_at(st.zone_idx);
    let zt = cal::zoned_time(ev.due_utc, zone);
    let mut sub = ui::Buf::new();
    let mut db = [0u8; 10];
    let mut hb = [0u8; 2];
    let mut mb = [0u8; 2];
    sub.s(cal::fmt_date_iso(zt.date, &mut db)).s(" ")
        .s(&cal::WEEKDAY_SUN0[zt.weekday as usize]).s(" ")
        .s(cal::fmt_two(zt.hour, &mut hb)).s(":").s(cal::fmt_two(zt.minute, &mut mb));
    let mut ring = Ring {
        kind: RING_EVENT,
        idx,
        title: [0u8; cal::TITLE_MAX],
        title_len: 0,
        sub: [0u8; 64],
        sub_len: 0,
    };
    copy_to(&mut ring.title, &mut ring.title_len, ev.title(), 20);
    copy_to(&mut ring.sub, &mut ring.sub_len, sub.str(), 32);
    st.ring = Some(ring);
    let _ = now_utc;
}

fn ring_alarm(st: &mut State, idx: usize, now_utc: i64) {
    let a = st.alarms[idx];
    let zone = cal::zone_at(st.zone_idx);
    let mut sub = ui::Buf::new();
    let mut hb = [0u8; 2];
    let mut mb = [0u8; 2];
    let mut db = [0u8; 10];
    let zt = cal::zoned_time(now_utc, zone);
    sub.s(cal::fmt_two(a.hour, &mut hb)).s(":").s(cal::fmt_two(a.minute, &mut mb))
        .s(" · ").s(cal::alarm_repeat_name(a.weekdays))
        .s(" · ").s(cal::fmt_date_iso(zt.date, &mut db));
    let title = if a.label().is_empty() { "闹钟" } else { a.label() };
    let mut ring = Ring {
        kind: RING_ALARM,
        idx,
        title: [0u8; cal::TITLE_MAX],
        title_len: 0,
        sub: [0u8; 64],
        sub_len: 0,
    };
    copy_to(&mut ring.title, &mut ring.title_len, title, 20);
    copy_to(&mut ring.sub, &mut ring.sub_len, sub.str(), 32);
    st.ring = Some(ring);
}

fn dismiss_ring(st: &mut State) {
    let Some(r) = st.ring.take() else { return };
    if r.kind == RING_EVENT {
        if r.idx < st.event_count {
            st.events[r.idx].reminded = true;
            st.events[r.idx].snooze_until = 0;
            let ok = persist_events(st);
            set_status(st, if ok { "提醒已关闭" } else { "提醒已关闭（写入文件失败）" });
        }
    } else {
        if r.idx < st.alarm_count {
            let one_shot = st.alarms[r.idx].weekdays == 0;
            if one_shot {
                st.alarms[r.idx].enabled = false;
            }
            st.snooze_until[r.idx] = 0;
            let ok = persist_alarms(st);
            set_status(st, if ok { "闹钟已关闭" } else { "闹钟已关闭（写入文件失败）" });
        }
    }
}

fn snooze_ring(st: &mut State, now_utc: i64) {
    let Some(r) = st.ring.take() else { return };
    if r.kind == RING_EVENT {
        if r.idx < st.event_count {
            st.events[r.idx].snooze(now_utc);
            set_status(st, "日程将在 5 分钟后再次提醒");
        }
    } else if r.idx < st.alarm_count {
        st.snooze_until[r.idx] = now_utc + cal::SNOOZE_SECS;
        st.last_keys[r.idx] = now_utc.div_euclid(60);
        set_status(st, "闹钟将在 5 分钟后再次响铃");
    }
}

fn check_rings(st: &mut State, now_utc: i64) {
    if st.ring.is_some() {
        return;
    }
    if let Some(idx) = cal::event_due_index(&st.events[..st.event_count], now_utc) {
        ring_event(st, idx, now_utc);
        sys::write(b"[CALENDAR] event reminder: ");
        sys::write(st.events[idx].title_bytes());
        sys::write(b"\n");
        return;
    }
    let zone = cal::zone_at(st.zone_idx);
    let mut expired_snooze = false;
    let mut i = 0usize;
    while i < st.alarm_count {
        if st.snooze_until[i] > 0 && now_utc > st.snooze_until[i] + cal::SNOOZE_GRACE_SECS {
            st.snooze_until[i] = 0;
            expired_snooze = true;
        }
        i += 1;
    }
    let _ = expired_snooze;
    if let Some(idx) = cal::alarm_due_index(
        &st.alarms[..st.alarm_count], now_utc, zone,
        &st.last_keys[..st.alarm_count], &st.snooze_until[..st.alarm_count],
    ) {
        st.last_keys[idx] = now_utc.div_euclid(60);
        ring_alarm(st, idx, now_utc);
        sys::write(b"[CALENDAR] alarm: ");
        sys::write(st.alarms[idx].label_bytes());
        sys::write(b"\n");
    }
}

/* ------------------------------------------------------------------ */
/* Keyboard and mouse                                                 */
/* ------------------------------------------------------------------ */

/// Returns true when the application should exit.
fn handle_key(st: &mut State, key: u32, now_utc: i64) -> bool {
    if st.ring.is_some() {
        if key == wm::KEY_ENTER || key == b' ' as u32 || key == wm::KEY_ESC {
            dismiss_ring(st);
        } else if key == b'S' as u32 || key == b's' as u32 {
            snooze_ring(st, now_utc);
        }
        return false;
    }

    if let Some(mut d) = st.event_draft {
        if key == wm::KEY_ESC {
            st.event_draft = None;
            set_status(st, "已取消编辑");
        } else if key == wm::KEY_ENTER {
            save_event_draft(st);
        } else if key == wm::KEY_TAB || key == wm::KEY_DOWN {
            d.focus = (d.focus + 1) % EVENT_FIELDS;
            st.event_draft = Some(d);
        } else if key == wm::KEY_UP {
            d.focus = (d.focus + EVENT_FIELDS - 1) % EVENT_FIELDS;
            st.event_draft = Some(d);
        } else if key == wm::KEY_LEFT || key == wm::KEY_RIGHT {
            let dir: i32 = if key == wm::KEY_LEFT { -1 } else { 1 };
            match d.focus {
                1 => d.date = cal::add_days(d.date, dir as i64),
                2 => d.hour = ((d.hour as i32 + dir).rem_euclid(24)) as u8,
                3 => d.minute = ((d.minute as i32 + dir * 5).rem_euclid(60)) as u8,
                4 => d.remind = cal::cycle_remind_preset(d.remind, dir),
                _ => {}
            }
            st.event_draft = Some(d);
        } else if key == wm::KEY_BACK {
            if d.focus == 0 {
                backspace_draft_text(&mut d.title, &mut d.title_len);
                st.event_draft = Some(d);
            }
        } else if d.focus == 0 {
            append_draft_text(&mut d.title, &mut d.title_len, key, cal::TITLE_MAX);
            st.event_draft = Some(d);
        }
        return false;
    }

    if let Some(mut d) = st.alarm_draft {
        if key == wm::KEY_ESC {
            st.alarm_draft = None;
            set_status(st, "已取消编辑");
        } else if key == wm::KEY_ENTER {
            save_alarm_draft(st);
        } else if key == wm::KEY_TAB || key == wm::KEY_DOWN {
            d.focus = (d.focus + 1) % ALARM_FIELDS;
            st.alarm_draft = Some(d);
        } else if key == wm::KEY_UP {
            d.focus = (d.focus + ALARM_FIELDS - 1) % ALARM_FIELDS;
            st.alarm_draft = Some(d);
        } else if key == wm::KEY_LEFT || key == wm::KEY_RIGHT {
            let dir: i32 = if key == wm::KEY_LEFT { -1 } else { 1 };
            match d.focus {
                0 => d.hour = ((d.hour as i32 + dir).rem_euclid(24)) as u8,
                1 => d.minute = ((d.minute as i32 + dir * 5).rem_euclid(60)) as u8,
                3 => d.weekdays = cal::cycle_repeat_mask(d.weekdays, dir),
                _ => {}
            }
            st.alarm_draft = Some(d);
        } else if key == wm::KEY_BACK {
            if d.focus == 2 {
                backspace_draft_text(&mut d.label, &mut d.label_len);
                st.alarm_draft = Some(d);
            }
        } else if d.focus == 2 {
            append_draft_text(&mut d.label, &mut d.label_len, key, cal::LABEL_MAX);
            st.alarm_draft = Some(d);
        }
        return false;
    }

    /* Normal mode. */
    if key == wm::KEY_ESC {
        return true;
    }
    if key == wm::KEY_TAB {
        st.tab = match st.tab {
            TAB_MONTH => TAB_EVENTS,
            TAB_EVENTS => TAB_ALARMS,
            _ => TAB_MONTH,
        };
        set_status(st, "");
        return false;
    }
    if key == b'Z' as u32 || key == b'z' as u32 {
        st.zone_idx = (st.zone_idx + 1) % cal::ZONE_COUNT;
        let zone = cal::zone_at(st.zone_idx);
        st.today = cal::zoned_time(now_utc, zone).date;
        let mut ob = [0u8; 9];
        let off = cal::format_offset(cal::zone_offset_minutes_at(zone, now_utc), &mut ob).unwrap_or(0);
        let os = core::str::from_utf8(&ob[..off]).unwrap_or("UTC");
        let mut msg = ui::Buf::new();
        msg.s("时区: ").s(zone.cn).s(" ").s(os);
        set_status(st, msg.str());
        return false;
    }
    if key == b'T' as u32 || key == b't' as u32 {
        let zone = cal::zone_at(st.zone_idx);
        st.today = cal::zoned_time(now_utc, zone).date;
        st.sel = st.today;
        set_status(st, "已回到今天");
        return false;
    }
    if key == b'N' as u32 || key == b'n' as u32 {
        if st.tab == TAB_ALARMS {
            open_alarm_new(st);
        } else {
            open_event_new(st);
        }
        return false;
    }
    if key == b'A' as u32 || key == b'a' as u32 {
        open_alarm_new(st);
        return false;
    }

    match st.tab {
        TAB_MONTH => {
            if key == wm::KEY_LEFT {
                st.sel = cal::add_days(st.sel, -1);
            } else if key == wm::KEY_RIGHT {
                st.sel = cal::add_days(st.sel, 1);
            } else if key == wm::KEY_UP {
                st.sel = cal::add_days(st.sel, -7);
            } else if key == wm::KEY_DOWN {
                st.sel = cal::add_days(st.sel, 7);
            } else if key == wm::KEY_PGUP {
                let (y, m, dd) = cal::shift_month(st.sel.year, st.sel.month, st.sel.day, -1);
                st.sel = cal::Date { year: y, month: m, day: dd };
            } else if key == wm::KEY_PGDN {
                let (y, m, dd) = cal::shift_month(st.sel.year, st.sel.month, st.sel.day, 1);
                st.sel = cal::Date { year: y, month: m, day: dd };
            }
        }
        TAB_EVENTS => {
            if st.event_count > 0 {
                if key == wm::KEY_UP {
                    st.ev_sel = st.ev_sel.saturating_sub(1);
                } else if key == wm::KEY_DOWN {
                    st.ev_sel = (st.ev_sel + 1).min(st.event_count - 1);
                } else if key == wm::KEY_ENTER {
                    open_event_edit(st);
                } else if key == wm::KEY_DELETE || key == b'D' as u32 || key == b'd' as u32 {
                    delete_event(st);
                } else if key == b' ' as u32 {
                    let i = st.ev_sel;
                    st.events[i].done = !st.events[i].done;
                    if !st.events[i].done {
                        st.events[i].reminded = false;
                        st.events[i].snooze_until = 0;
                    }
                    let ok = persist_events(st);
                    set_status(st, if ok { "日程状态已保存" } else { "日程状态已保存到内存" });
                }
                keep_visible(st.ev_sel, &mut st.ev_scroll, EV_VISIBLE, st.event_count);
            }
        }
        TAB_ALARMS => {
            if st.alarm_count > 0 {
                if key == wm::KEY_UP {
                    st.alarm_sel = st.alarm_sel.saturating_sub(1);
                } else if key == wm::KEY_DOWN {
                    st.alarm_sel = (st.alarm_sel + 1).min(st.alarm_count - 1);
                } else if key == wm::KEY_ENTER {
                    open_alarm_edit(st);
                } else if key == wm::KEY_DELETE || key == b'D' as u32 || key == b'd' as u32 {
                    delete_alarm(st);
                } else if key == b' ' as u32 {
                    let i = st.alarm_sel;
                    st.alarms[i].enabled = !st.alarms[i].enabled;
                    if !st.alarms[i].enabled {
                        st.snooze_until[i] = 0;
                    }
                    let ok = persist_alarms(st);
                    set_status(st, if ok { "闹钟状态已保存" } else { "闹钟状态已保存到内存" });
                }
                keep_visible(st.alarm_sel, &mut st.alarm_scroll, AL_VISIBLE, st.alarm_count);
            }
        }
        _ => {}
    }
    false
}

fn handle_click(st: &mut State, x: i32, y: i32, now_utc: i64) {
    if st.ring.is_some() {
        if ui::inside(RING_DISMISS, x, y) {
            dismiss_ring(st);
        } else if ui::inside(RING_SNOOZE, x, y) {
            snooze_ring(st, now_utc);
        }
        return;
    }
    /* Header zone label cycles zones. */
    if ui::inside((540, 8, 220, 56), x, y) {
        st.zone_idx = (st.zone_idx + 1) % cal::ZONE_COUNT;
        let zone = cal::zone_at(st.zone_idx);
        st.today = cal::zoned_time(now_utc, zone).date;
        return;
    }
    /* Tabs. */
    for (i, (_, kind)) in TABS.iter().enumerate() {
        if ui::inside(current_tab_rect(i), x, y) {
            st.tab = *kind;
            st.event_draft = None;
            st.alarm_draft = None;
            set_status(st, "");
            return;
        }
    }
    /* Draft field focus by click. */
    if st.event_draft.is_some() {
        let mut f = 0u8;
        while f < EVENT_FIELDS {
            if ui::inside(event_field_rect(f), x, y) {
                if let Some(mut d) = st.event_draft {
                    d.focus = f;
                    st.event_draft = Some(d);
                }
                return;
            }
            f += 1;
        }
    }
    if st.alarm_draft.is_some() {
        let mut f = 0u8;
        while f < ALARM_FIELDS {
            if ui::inside(alarm_field_rect(f), x, y) {
                if let Some(mut d) = st.alarm_draft {
                    d.focus = f;
                    st.alarm_draft = Some(d);
                }
                return;
            }
            f += 1;
        }
    }
    /* Bottom buttons. */
    if ui::inside(bottom_rect(0), x, y) {
        if st.event_draft.is_some() {
            save_event_draft(st);
        } else if st.alarm_draft.is_some() {
            save_alarm_draft(st);
        } else if st.tab == TAB_ALARMS {
            open_alarm_new(st);
        } else {
            open_event_new(st);
        }
        return;
    }
    if ui::inside(bottom_rect(1), x, y) {
        if st.event_draft.is_some() {
            st.event_draft = None;
            set_status(st, "已取消编辑");
        } else if st.alarm_draft.is_some() {
            st.alarm_draft = None;
            set_status(st, "已取消编辑");
        } else if st.tab == TAB_MONTH {
            let zone = cal::zone_at(st.zone_idx);
            st.today = cal::zoned_time(now_utc, zone).date;
            st.sel = st.today;
        } else if st.tab == TAB_EVENTS {
            open_event_edit(st);
        } else {
            open_alarm_edit(st);
        }
        return;
    }
    if ui::inside(bottom_rect(2), x, y) {
        if st.tab == TAB_MONTH && st.event_draft.is_none() && st.alarm_draft.is_none() {
            st.zone_idx = (st.zone_idx + 1) % cal::ZONE_COUNT;
            let zone = cal::zone_at(st.zone_idx);
            st.today = cal::zoned_time(now_utc, zone).date;
        } else if st.tab == TAB_EVENTS && st.event_draft.is_none() && st.event_count > 0 {
            let i = st.ev_sel;
            st.events[i].done = !st.events[i].done;
            if !st.events[i].done {
                st.events[i].reminded = false;
                st.events[i].snooze_until = 0;
            }
            let _ = persist_events(st);
        } else if st.tab == TAB_ALARMS && st.alarm_draft.is_none() && st.alarm_count > 0 {
            let i = st.alarm_sel;
            st.alarms[i].enabled = !st.alarms[i].enabled;
            if !st.alarms[i].enabled {
                st.snooze_until[i] = 0;
            }
            let _ = persist_alarms(st);
        }
        return;
    }
    if ui::inside(bottom_rect(3), x, y) {
        if st.tab == TAB_EVENTS && st.event_draft.is_none() {
            delete_event(st);
        } else if st.tab == TAB_ALARMS && st.alarm_draft.is_none() {
            delete_alarm(st);
        }
        return;
    }
    /* Content clicks. */
    match st.tab {
        TAB_MONTH => {
            if ui::inside((GRID_X, GRID_Y, CELL_W * 7, CELL_H * 6), x, y) {
                let col = ((x - GRID_X as i32) / CELL_W as i32) as i64;
                let row = ((y - GRID_Y as i32) / CELL_H as i32) as i64;
                let first = cal::Date { year: st.sel.year, month: st.sel.month, day: 1 };
                let offset = cal::weekday_mon0(first) as i64;
                st.sel = cal::add_days(first, row * 7 + col - offset);
            }
        }
        TAB_EVENTS => {
            if st.event_draft.is_none() && ui::inside((LIST_X + 8, 146, LIST_W - 16, 308), x, y) {
                let row = ((y - 146) / LIST_ROW_H as i32) as usize;
                let idx = st.ev_scroll + row;
                if idx < st.event_count {
                    st.ev_sel = idx;
                }
            }
        }
        TAB_ALARMS => {
            if st.alarm_draft.is_none() && ui::inside((LIST_X + 8, 146, LIST_W - 16, 316), x, y) {
                let row = ((y - 146) / ALARM_ROW_H as i32) as usize;
                let idx = st.alarm_scroll + row;
                if idx < st.alarm_count {
                    st.alarm_sel = idx;
                }
            }
        }
        _ => {}
    }
}

/* ------------------------------------------------------------------ */
/* Drawing                                                            */
/* ------------------------------------------------------------------ */

fn draw_header(win: &mut wm::Win, st: &State, accent: u32) {
    let zone = cal::zone_at(st.zone_idx);
    let zt = cal::zoned_time(st.now_utc, zone);
    let on = ui::on_color(accent);
    win.fill(0, 0, ui::cw(), 72, accent);
    win.text_big(18, 10, on, ui::l("时区日历", "Calendar"));

    let mut right = ui::Buf::new();
    let mut ob = [0u8; 9];
    let os = match cal::format_offset(zt.offset_min, &mut ob) {
        Some(n) => core::str::from_utf8(&ob[..n]).unwrap_or("UTC"),
        None => "UTC",
    };
    right.s(zone.cn).s(" ").s(os);
    let rw = ui::width(right.str());
    win.text(ui::cw() - rw - 16, 16, on, right.str());

    let mut db = [0u8; 10];
    let mut hb = [0u8; 2];
    let mut mb = [0u8; 2];
    let mut sb = [0u8; 2];
    let mut line = ui::Buf::new();
    if !st.rtc_ok {
        line.s("RTC! ");
    }
    line.s(cal::fmt_date_iso(zt.date, &mut db))
        .s(" ").s(&cal::WEEKDAY_SUN0[zt.weekday as usize])
        .s(" ").s(cal::fmt_two(zt.hour, &mut hb)).s(":")
        .s(cal::fmt_two(zt.minute, &mut mb)).s(":")
        .s(cal::fmt_two(zt.second, &mut sb));
    if let Some(l) = cal::solar_to_lunar(zt.date) {
        let (stem, branch) = cal::ganzhi_year(l.year);
        line.s(" · ").s(stem).s(branch).s("年 ")
            .s(cal::lunar_month_name(l.month, l.is_leap))
            .s(cal::lunar_day_name(l.day));
    }
    win.text(18, 42, on, line.str());
}

fn draw_tabs(win: &mut wm::Win, st: &State, accent: u32) {
    for (i, (name, kind)) in TABS.iter().enumerate() {
        let (x, y, w, h) = current_tab_rect(i);
        if st.tab == *kind {
            ui::button(win, x, y, w, h, name, accent);
        } else {
            ui::ghost(win, x, y, w, h, name);
        }
    }
}

fn event_on_date(st: &State, date: cal::Date, zone: &cal::Zone) -> bool {
    let mut i = 0usize;
    while i < st.event_count {
        let ev = &st.events[i];
        if !ev.done && cal::zoned_time(ev.due_utc, zone).date == date {
            return true;
        }
        i += 1;
    }
    false
}

fn draw_month(win: &mut wm::Win, st: &State, accent: u32) {
    let zone = cal::zone_at(st.zone_idx);
    let on = ui::on_color(accent);

    /* Weekday header (Monday first). */
    let mut col = 0usize;
    while col < 7 {
        let x = GRID_X + col as i16 * CELL_W;
        win.fill(x, 116, CELL_W - 2, 22, ui::card_bg());
        win.text(x + 20, 119, ui::dim(), cal::WEEKDAY_MON0[col]);
        col += 1;
    }

    let first = cal::Date { year: st.sel.year, month: st.sel.month, day: 1 };
    let offset = cal::weekday_mon0(first) as i64;
    let mut idx = 0i64;
    while idx < 42 {
        let date = cal::add_days(first, idx - offset);
        let x = GRID_X + (idx % 7) as i16 * CELL_W;
        let y = GRID_Y + (idx / 7) as i16 * CELL_H;
        let in_month = date.month == st.sel.month && date.year == st.sel.year;
        let selected = date == st.sel;
        let today = date == st.today;
        if selected {
            win.fill(x + 1, y + 1, CELL_W - 2, CELL_H - 2, accent);
        } else if in_month {
            win.fill(x + 1, y + 1, CELL_W - 2, CELL_H - 2, ui::card_bg());
        } else {
            win.fill(x + 1, y + 1, CELL_W - 2, CELL_H - 2, ui::bg());
        }
        if today && !selected {
            win.fill(x + 1, y + 1, CELL_W - 2, 3, accent);
        }
        let fg = if selected { on } else if in_month { ui::text() } else { ui::dim() };
        let mut daybuf = [0u8; 12];
        let ds = ui::fmt_u32(date.day as u32, &mut daybuf);
        win.text(x + 8, y + 7, if today && !selected { accent } else { fg }, ds);

        /* Bottom line: holiday name wins, otherwise lunar day/month. */
        let hol = cal::holidays_for(date);
        if let Some(tag) = hol.get(0) {
            let color = if selected {
                on
            } else if tag.kind == cal::HolidayKind::Statutory {
                ui::danger()
            } else {
                ui::warn()
            };
            win.text(x + 8, y + 34, color, tag.name);
        } else if let Some(l) = cal::solar_to_lunar(date) {
            let label = if l.day == 1 {
                cal::lunar_month_name(l.month, l.is_leap)
            } else {
                cal::lunar_day_name(l.day)
            };
            let color = if selected { on } else if in_month { ui::dim() } else { ui::line() };
            win.text(x + 8, y + 34, color, label);
        }
        if event_on_date(st, date, zone) {
            win.fill(x + CELL_W - 13, y + 8, 5, 5, if selected { on } else { ui::warn() });
        }
        idx += 1;
    }

    /* Right detail panel. */
    let date = st.sel;
    ui::card(win, RIGHT_X, GRID_Y, RIGHT_W, 336);
    let mut db = [0u8; 10];
    let ds = cal::fmt_date_iso(date, &mut db);
    win.text(RIGHT_X + 14, GRID_Y + 12, ui::text(), ds);
    win.text(RIGHT_X + 14, GRID_Y + 32, accent,
             cal::WEEKDAY_SUN0[cal::weekday_sun0(date) as usize]);
    if let Some(l) = cal::solar_to_lunar(date) {
        let mut b = ui::Buf::new();
        b.s("农历 ").s(cal::lunar_month_name(l.month, l.is_leap))
            .s(cal::lunar_day_name(l.day));
        win.text(RIGHT_X + 14, GRID_Y + 56, ui::text(), b.str());
        let (stem, branch) = cal::ganzhi_year(l.year);
        let mut g = ui::Buf::new();
        g.s(stem).s(branch).s("年 · ").s(cal::zodiac(l.year)).s("年");
        win.text(RIGHT_X + 14, GRID_Y + 78, ui::dim(), g.str());
    }
    let hols = cal::holidays_for(date);
    if hols.is_empty() {
        win.text(RIGHT_X + 14, GRID_Y + 104, ui::line(), "无节日标记");
    } else {
        let mut i = 0usize;
        while i < hols.len() && i < 3 {
            if let Some(tag) = hols.get(i) {
                let color = if tag.kind == cal::HolidayKind::Statutory { ui::danger() } else { ui::warn() };
                let mut b = ui::Buf::new();
                b.s(if tag.kind == cal::HolidayKind::Statutory { "[假] " } else { "[节] " })
                    .s(tag.name);
                win.text(RIGHT_X + 14, GRID_Y + 102 + i as i16 * 20, color, b.str());
            }
            i += 1;
        }
    }
    ui::divider(win, RIGHT_X + 12, GRID_Y + 164, RIGHT_W - 24);
    let zt = cal::zoned_time(st.now_utc, zone);
    let mut zb = ui::Buf::new();
    let mut ob = [0u8; 9];
    let mut hb = [0u8; 2];
    let mut mb = [0u8; 2];
    zb.s("时区 ").s(zone.cn).s(" ");
    if let Some(n) = cal::format_offset(zt.offset_min, &mut ob) {
        zb.s(core::str::from_utf8(&ob[..n]).unwrap_or("UTC"));
    }
    win.text(RIGHT_X + 14, GRID_Y + 174, ui::accent(), zb.str());
    let mut tb = ui::Buf::new();
    tb.s("此刻 ").s(cal::fmt_two(zt.hour, &mut hb)).s(":").s(cal::fmt_two(zt.minute, &mut mb));
    win.text(RIGHT_X + 14, GRID_Y + 194, ui::text(), tb.str());

    ui::section(win, RIGHT_X + 14, GRID_Y + 222, "当日日程");
    let mut shown = 0usize;
    let mut total = 0usize;
    let mut i = 0usize;
    while i < st.event_count {
        let ev = &st.events[i];
        let ez = cal::zoned_time(ev.due_utc, zone);
        if ez.date == date && !ev.done {
            total += 1;
            if shown < 3 {
                let mut eb = ui::Buf::new();
                let mut eh = [0u8; 2];
                let mut em = [0u8; 2];
                eb.s(cal::fmt_two(ez.hour, &mut eh)).s(":").s(cal::fmt_two(ez.minute, &mut em))
                    .s(" ").s(clip_chars(ev.title(), 12));
                win.text(RIGHT_X + 14, GRID_Y + 242 + shown as i16 * 20, ui::text(), eb.str());
                shown += 1;
            }
        }
        i += 1;
    }
    if total == 0 {
        win.text(RIGHT_X + 14, GRID_Y + 242, ui::dim(), "暂无日程");
    } else if total > shown {
        let mut more = ui::Buf::new();
        more.s("另有 ").num((total - shown) as u32).s(" 条");
        win.text(RIGHT_X + 14, GRID_Y + 242 + shown as i16 * 20, ui::dim(), more.str());
    }
    win.text(RIGHT_X + 14, GRID_Y + 310, ui::dim(), "N 新建 · Z 切换时区");
}

fn draw_event_row(win: &mut wm::Win, st: &State, i: usize, y: i16, accent: u32) {
    let zone = cal::zone_at(st.zone_idx);
    let ev = &st.events[i];
    let selected = i == st.ev_sel;
    let on = ui::on_color(accent);
    if selected {
        win.fill(LIST_X + 8, y, LIST_W - 16, LIST_ROW_H - 4, accent);
    } else {
        win.fill(LIST_X + 8, y, LIST_W - 16, LIST_ROW_H - 4, ui::bg());
    }
    let fg = if selected { on } else { ui::text() };
    let sub = if selected { on } else { ui::dim() };
    let zt = cal::zoned_time(ev.due_utc, zone);
    let mut db = [0u8; 10];
    let mut hb = [0u8; 2];
    let mut mb = [0u8; 2];
    let mut line = ui::Buf::new();
    line.s(cal::fmt_date_iso(zt.date, &mut db)).s(" ")
        .s(&cal::WEEKDAY_SUN0[zt.weekday as usize]).s(" ")
        .s(cal::fmt_two(zt.hour, &mut hb)).s(":").s(cal::fmt_two(zt.minute, &mut mb));
    if ev.done {
        line.s(" · 已完成");
    } else if ev.reminded {
        line.s(" · 已提醒");
    }
    win.text(LIST_X + 16, y + 4, sub, line.str());
    let mut title = ui::Buf::new();
    title.s(if ev.done { "[x] " } else { "[ ] " }).s(clip_chars(ev.title(), 22));
    win.text(LIST_X + 16, y + 19, fg, title.str());
    let mut rb = ui::Buf::new();
    if ev.remind_before == 0 {
        rb.s("准时");
    } else if ev.remind_before >= 1440 {
        rb.s("提前1天");
    } else {
        rb.s("提前").num(ev.remind_before as u32).s("分");
    }
    let rw = ui::width(rb.str());
    win.text(LIST_X + LIST_W - 16 - rw, y + 19, sub, rb.str());
}

fn draw_event_draft(win: &mut wm::Win, d: &EventDraft, st: &State, accent: u32) {
    let x = DETAIL_X + 14;
    win.text(x, 128, ui::text(), if d.edit_idx >= 0 { "编辑日程" } else { "新建日程" });
    /* Field 0: title */
    let r = event_field_rect(0);
    win.fill(r.0, r.1, r.2, r.3, ui::bg());
    if d.focus == 0 {
        win.round_frame(r.0, r.1, r.2, r.3, 2, accent);
    }
    win.text(r.0 + 8, r.1 + 4, ui::dim(), "标题");
    let title = core::str::from_utf8(&d.title[..d.title_len]).unwrap_or("");
    if title.is_empty() {
        win.text(r.0 + 8, r.1 + 20, ui::line(),
                 if d.focus == 0 { "输入标题…" } else { "(未命名)" });
    } else {
        win.text(r.0 + 8, r.1 + 20, ui::text(), clip_chars(title, 18));
    }

    const LABELS: [&str; 5] = ["标题", "日期", "时", "分", "提前提醒"];
    let mut f = 1u8;
    while f < EVENT_FIELDS {
        let rr = event_field_rect(f);
        if d.focus == f {
            win.fill(rr.0, rr.1, rr.2, rr.3, ui::bg());
            win.round_frame(rr.0, rr.1, rr.2, rr.3, 2, accent);
        }
        win.text(rr.0 + 8, rr.1 + 6, if d.focus == f { accent } else { ui::dim() }, LABELS[f as usize]);
        let mut v = ui::Buf::new();
        match f {
            1 => {
                let mut db = [0u8; 10];
                v.s(cal::fmt_date_iso(d.date, &mut db)).s(" ")
                    .s(&cal::WEEKDAY_SUN0[cal::weekday_sun0(d.date) as usize]);
            }
            2 => { v.num(d.hour as u32).s(" 时"); }
            3 => { v.num(d.minute as u32).s(" 分"); }
            4 => {
                if d.remind == 0 { v.s("准时"); }
                else if d.remind >= 1440 { v.s("提前 1 天"); }
                else { v.s("提前 ").num(d.remind as u32).s(" 分钟"); }
            }
            _ => {}
        }
        let vw = ui::width(v.str());
        win.text(rr.0 + rr.2 - vw - 8, rr.1 + 6, ui::text(), v.str());
        f += 1;
    }
    ui::divider(win, x, 370, DETAIL_W - 28);
    win.text(x, 380, ui::dim(), "Tab / ↑↓ 切换字段");
    win.text(x, 398, ui::dim(), "←→ 调整日期时间与提前量");
    win.text(x, 416, ui::text(), "Enter 保存 · Esc 取消");
    let _ = st;
}

fn draw_events(win: &mut wm::Win, st: &State, accent: u32) {
    ui::card(win, LIST_X, PANEL_Y, LIST_W, PANEL_H);
    let mut hb = ui::Buf::new();
    hb.s("日程列表  ").num(st.event_count as u32).s(" / ").num(cal::MAX_EVENTS as u32);
    win.text(LIST_X + 14, 126, ui::dim(), hb.str());
    if st.event_count == 0 {
        win.text(LIST_X + 80, 220, ui::dim(), "暂无日程");
        win.text(LIST_X + 56, 242, ui::line(), "按 N 新建第一条日程");
    } else {
        let mut row = 0usize;
        while row < EV_VISIBLE {
            let i = st.ev_scroll + row;
            if i >= st.event_count {
                break;
            }
            draw_event_row(win, st, i, 146 + row as i16 * LIST_ROW_H, accent);
            row += 1;
        }
    }
    ui::card(win, DETAIL_X, PANEL_Y, DETAIL_W, PANEL_H);
    if let Some(d) = st.event_draft {
        draw_event_draft(win, &d, st, accent);
    } else if st.event_count == 0 {
        win.text(DETAIL_X + 16, 136, ui::text(), "日程详情");
        win.text(DETAIL_X + 16, 166, ui::dim(), "选择一条日程查看或编辑");
        win.text(DETAIL_X + 16, 190, ui::dim(), "提醒会在设定时间前弹出");
    } else {
        let ev = &st.events[st.ev_sel.min(st.event_count - 1)];
        let zone = cal::zone_at(st.zone_idx);
        let zt = cal::zoned_time(ev.due_utc, zone);
        win.text(DETAIL_X + 16, 130, ui::text(), "日程详情");
        win.text(DETAIL_X + 16, 160, accent, clip_chars(ev.title(), 18));
        let mut db = [0u8; 10];
        let mut hb = [0u8; 2];
        let mut mb = [0u8; 2];
        let mut b = ui::Buf::new();
        b.s(cal::fmt_date_iso(zt.date, &mut db)).s(" ")
            .s(&cal::WEEKDAY_SUN0[zt.weekday as usize]).s(" ")
            .s(cal::fmt_two(zt.hour, &mut hb)).s(":").s(cal::fmt_two(zt.minute, &mut mb));
        win.text(DETAIL_X + 16, 190, ui::text(), b.str());
        let mut rb = ui::Buf::new();
        if ev.remind_before == 0 { rb.s("提醒：准时"); }
        else if ev.remind_before >= 1440 { rb.s("提醒：提前 1 天"); }
        else { rb.s("提醒：提前 ").num(ev.remind_before as u32).s(" 分钟"); }
        win.text(DETAIL_X + 16, 216, ui::dim(), rb.str());
        win.text(DETAIL_X + 16, 240, if ev.done { ui::good() } else { ui::text() },
                 if ev.done { "状态：已完成" } else if ev.reminded { "状态：已提醒" } else { "状态：待提醒" });
        let mut zb = ui::Buf::new();
        let mut ob = [0u8; 9];
        zb.s("时区：").s(zone.cn).s(" ");
        if let Some(n) = cal::format_offset(zt.offset_min, &mut ob) {
            zb.s(core::str::from_utf8(&ob[..n]).unwrap_or("UTC"));
        }
        win.text(DETAIL_X + 16, 264, ui::dim(), zb.str());
        let mut lb = ui::Buf::new();
        if let Some(l) = cal::solar_to_lunar(zt.date) {
            lb.s("农历：").s(cal::lunar_month_name(l.month, l.is_leap)).s(cal::lunar_day_name(l.day));
            win.text(DETAIL_X + 16, 288, ui::dim(), lb.str());
        }
        let hols = cal::holidays_for(zt.date);
        if let Some(tag) = hols.get(0) {
            win.text(DETAIL_X + 16, 312, ui::warn(), tag.name);
        }
        ui::divider(win, DETAIL_X + 14, 340, DETAIL_W - 28);
        win.text(DETAIL_X + 16, 352, ui::dim(), "Enter 编辑 · Space 完成切换");
        win.text(DETAIL_X + 16, 370, ui::dim(), "Delete 删除 · N 新建");
    }
}

fn draw_alarm_row(win: &mut wm::Win, st: &State, i: usize, y: i16, accent: u32) {
    let a = &st.alarms[i];
    let selected = i == st.alarm_sel;
    let on = ui::on_color(accent);
    if selected {
        win.fill(LIST_X + 8, y, LIST_W - 16, ALARM_ROW_H - 4, accent);
    } else {
        win.fill(LIST_X + 8, y, LIST_W - 16, ALARM_ROW_H - 4, ui::bg());
    }
    let fg = if selected { on } else { if a.enabled { ui::text() } else { ui::dim() } };
    let sub = if selected { on } else { ui::dim() };
    let mut hb = [0u8; 2];
    let mut mb = [0u8; 2];
    let mut tb = ui::Buf::new();
    tb.s(cal::fmt_two(a.hour, &mut hb)).s(":").s(cal::fmt_two(a.minute, &mut mb));
    win.text_big(LIST_X + 18, y + 6, fg, tb.str());
    win.text(LIST_X + 126, y + 4, fg, clip_chars(if a.label().is_empty() { "闹钟" } else { a.label() }, 14));
    win.text(LIST_X + 126, y + 22, sub, cal::alarm_repeat_name(a.weekdays));
    let mut sb = ui::Buf::new();
    sb.s(if a.enabled { "[开]" } else { "[关]" });
    let sw = ui::width(sb.str());
    win.text(LIST_X + LIST_W - 20 - sw, y + 13, fg, sb.str());
}

fn draw_alarm_draft(win: &mut wm::Win, d: &AlarmDraft, accent: u32) {
    let x = DETAIL_X + 14;
    win.text(x, 128, ui::text(), if d.edit_idx >= 0 { "编辑闹钟" } else { "新建闹钟" });
    const LABELS: [&str; 4] = ["时", "分", "标签", "重复"];
    let mut f = 0u8;
    while f < ALARM_FIELDS {
        let rr = alarm_field_rect(f);
        win.fill(rr.0, rr.1, rr.2, rr.3, ui::bg());
        if d.focus == f {
            win.round_frame(rr.0, rr.1, rr.2, rr.3, 2, accent);
        }
        win.text(rr.0 + 8, rr.1 + 6, if d.focus == f { accent } else { ui::dim() }, LABELS[f as usize]);
        match f {
            0 => {
                let mut v = ui::Buf::new();
                v.num(d.hour as u32).s(" 时");
                let w = ui::width(v.str());
                win.text(rr.0 + rr.2 - w - 8, rr.1 + 6, ui::text(), v.str());
            }
            1 => {
                let mut v = ui::Buf::new();
                v.num(d.minute as u32).s(" 分");
                let w = ui::width(v.str());
                win.text(rr.0 + rr.2 - w - 8, rr.1 + 6, ui::text(), v.str());
            }
            2 => {
                let label = core::str::from_utf8(&d.label[..d.label_len]).unwrap_or("");
                if label.is_empty() {
                    win.text(rr.0 + 8, rr.1 + 22, ui::line(),
                             if d.focus == 2 { "输入标签…" } else { "(默认: 闹钟)" });
                } else {
                    win.text(rr.0 + 8, rr.1 + 22, ui::text(), clip_chars(label, 16));
                }
            }
            3 => {
                let v = cal::alarm_repeat_name(d.weekdays);
                let w = ui::width(v);
                win.text(rr.0 + rr.2 - w - 8, rr.1 + 6, ui::text(), v);
            }
            _ => {}
        }
        f += 1;
    }
    ui::divider(win, x, 370, DETAIL_W - 28);
    win.text(x, 380, ui::dim(), "Tab / ↑↓ 切换字段");
    win.text(x, 398, ui::dim(), "←→ 调整时分、重复方式");
    win.text(x, 416, ui::text(), "Enter 保存 · Esc 取消");
}

fn draw_alarms(win: &mut wm::Win, st: &State, accent: u32) {
    ui::card(win, LIST_X, PANEL_Y, LIST_W, PANEL_H);
    let mut hb = ui::Buf::new();
    hb.s("闹钟列表  ").num(st.alarm_count as u32).s(" / ").num(cal::MAX_ALARMS as u32);
    win.text(LIST_X + 14, 126, ui::dim(), hb.str());
    if st.alarm_count == 0 {
        win.text(LIST_X + 80, 220, ui::dim(), "暂无闹钟");
        win.text(LIST_X + 56, 242, ui::line(), "按 N 新建第一个闹钟");
    } else {
        let mut row = 0usize;
        while row < AL_VISIBLE {
            let i = st.alarm_scroll + row;
            if i >= st.alarm_count {
                break;
            }
            draw_alarm_row(win, st, i, 146 + row as i16 * ALARM_ROW_H, accent);
            row += 1;
        }
    }
    ui::card(win, DETAIL_X, PANEL_Y, DETAIL_W, PANEL_H);
    if let Some(d) = st.alarm_draft {
        draw_alarm_draft(win, &d, accent);
    } else if st.alarm_count == 0 {
        win.text(DETAIL_X + 16, 136, ui::text(), "闹钟详情");
        win.text(DETAIL_X + 16, 166, ui::dim(), "选择或新建闹钟");
    } else {
        let a = &st.alarms[st.alarm_sel.min(st.alarm_count - 1)];
        let zone = cal::zone_at(st.zone_idx);
        win.text(DETAIL_X + 16, 130, ui::text(), "闹钟详情");
        let mut hb = [0u8; 2];
        let mut mb = [0u8; 2];
        let mut tb = ui::Buf::new();
        tb.s(cal::fmt_two(a.hour, &mut hb)).s(":").s(cal::fmt_two(a.minute, &mut mb));
        win.text_big(DETAIL_X + 16, 158, accent, tb.str());
        win.text(DETAIL_X + 16, 196, ui::text(), clip_chars(if a.label().is_empty() { "闹钟" } else { a.label() }, 16));
        win.text(DETAIL_X + 16, 222, ui::dim(), cal::alarm_repeat_name(a.weekdays));
        win.text(DETAIL_X + 16, 246, if a.enabled { ui::good() } else { ui::dim() },
                 if a.enabled { "状态：已启用" } else { "状态：已关闭" });
        if let Some((date, h, m)) = a.next_trigger(st.now_utc, zone) {
            let mut db = [0u8; 10];
            let mut nb = ui::Buf::new();
            let mut h2 = [0u8; 2];
            let mut m2 = [0u8; 2];
            nb.s("下次：").s(cal::fmt_date_iso(date, &mut db)).s(" ")
                .s(cal::fmt_two(h, &mut h2)).s(":").s(cal::fmt_two(m, &mut m2));
            win.text(DETAIL_X + 16, 274, ui::dim(), nb.str());
        } else if a.weekdays == 0 && !a.enabled {
            win.text(DETAIL_X + 16, 274, ui::line(), "一次性闹钟已响过");
        } else {
            win.text(DETAIL_X + 16, 274, ui::line(), "无后续响铃");
        }
        ui::divider(win, DETAIL_X + 14, 306, DETAIL_W - 28);
        win.text(DETAIL_X + 16, 318, ui::dim(), "Enter 编辑 · Space 启停");
        win.text(DETAIL_X + 16, 336, ui::dim(), "Delete 删除 · N 新建");
        win.text(DETAIL_X + 16, 360, ui::line(), "仅在日历运行时提醒/响铃");
        win.text(DETAIL_X + 16, 378, ui::line(), "闹钟为静音视觉弹窗（无音频输出）");
    }
}

fn draw_bottom(win: &mut wm::Win, st: &State, accent: u32) {
    let event_draft = st.event_draft.is_some();
    let alarm_draft = st.alarm_draft.is_some();
    let labels: [&str; 4] = if event_draft || alarm_draft {
        ["保存", "取消", "", ""]
    } else if st.tab == TAB_MONTH {
        ["新建日程", "今天", "切换时区", ""]
    } else if st.tab == TAB_EVENTS {
        ["新建日程", "编辑", "完成切换", "删除"]
    } else {
        ["新建闹钟", "编辑", "启停", "删除"]
    };
    let mut i = 0usize;
    while i < 4 {
        if !labels[i].is_empty() {
            let (x, y, w, h) = bottom_rect(i);
            if i == 0 {
                ui::button(win, x, y, w, h, labels[i], accent);
            } else {
                ui::ghost(win, x, y, w, h, labels[i]);
            }
        }
        i += 1;
    }
    let hint = if event_draft || alarm_draft {
        "输入文字；Tab/↑↓ 换字段；←→ 调整；Enter 保存；Esc 取消"
    } else if st.tab == TAB_MONTH {
        "←→↑↓ 选日 · PgUp/PgDn 翻月 · T 今天 · Z 时区 · N 日程 · A 闹钟 · Tab 页签"
    } else if st.tab == TAB_EVENTS {
        "↑↓ 选择 · Enter 编辑 · Space 完成 · Delete 删除 · N 新建 · Tab 页签"
    } else {
        "↑↓ 选择 · Enter 编辑 · Space 启停 · Delete 删除 · N 新建 · Tab 页签"
    };
    let status = st.status_str();
    if !status.is_empty() {
        win.text(16, 518, ui::accent(), status);
    } else {
        win.text(16, 518, ui::dim(), hint);
    }
}

fn draw_ring(win: &mut wm::Win, st: &State, r: &Ring, accent: u32) {
    let on = ui::on_color(accent);
    win.round_fill(RING_X, RING_Y, RING_W, RING_H, 4, ui::card_bg());
    win.round_frame(RING_X, RING_Y, RING_W, RING_H, 4, accent);
    win.round_fill(RING_X, RING_Y, RING_W, 52, 4, accent);
    let head = if r.kind == RING_EVENT { "日程提醒" } else { "闹钟响了" };
    win.text_big(RING_X + 20, RING_Y + 14, on, head);
    let mut tb = [0u8; cal::TITLE_MAX];
    let tn = r.title_len.min(tb.len());
    tb[..tn].copy_from_slice(&r.title[..tn]);
    let title = core::str::from_utf8(&tb[..tn]).unwrap_or("");
    win.text_big(RING_X + 24, RING_Y + 72, ui::text(), title);
    let mut sb = [0u8; 64];
    let sn = r.sub_len.min(sb.len());
    sb[..sn].copy_from_slice(&r.sub[..sn]);
    let sub = core::str::from_utf8(&sb[..sn]).unwrap_or("");
    win.text(RING_X + 24, RING_Y + 112, ui::dim(), sub);
    if r.kind == RING_EVENT {
        win.text(RING_X + 24, RING_Y + 136, ui::dim(), "按 Enter/空格 关闭，S 稍后 5 分钟提醒");
    } else {
        win.text(RING_X + 24, RING_Y + 136, ui::dim(), "按 Enter/空格 关闭，S 稍后 5 分钟再响");
    }
    ui::button(win, RING_DISMISS.0, RING_DISMISS.1, RING_DISMISS.2, RING_DISMISS.3,
               "知道了", accent);
    ui::ghost(win, RING_SNOOZE.0, RING_SNOOZE.1, RING_SNOOZE.2, RING_SNOOZE.3,
              "稍后 5 分钟");
    let _ = st;
}

fn draw(win: &mut wm::Win, st: &State, accent: u32) {
    win.clear();
    win.fill(0, 0, ui::cw(), ui::ch(), ui::bg());
    draw_header(win, st, accent);
    draw_tabs(win, st, accent);
    match st.tab {
        TAB_MONTH => draw_month(win, st, accent),
        TAB_EVENTS => draw_events(win, st, accent),
        TAB_ALARMS => draw_alarms(win, st, accent),
        _ => {}
    }
    draw_bottom(win, st, accent);
    if let Some(r) = st.ring {
        draw_ring(win, st, &r, accent);
    }
    win.invalidate();
}

/* ------------------------------------------------------------------ */
/* Entry point                                                        */
/* ------------------------------------------------------------------ */

#[no_mangle]
pub extern "C" fn _start() -> ! {
    sys::write(b"[APP] calendar up\n");
    let Some(wm_port) = ipc::lookup(wm::PORT_NAME) else { sys::exit(1) };
    let Some(sys_port) = ipc::lookup(sinfo::PORT_NAME) else { sys::exit(2) };

    let (now_utc, rtc_ok) = current_utc();
    let tz = sys::tz_hours().unwrap_or(8);
    let zone_idx = cal::find_zone_by_std_hours(tz);
    let mut st = State::new(now_utc, rtc_ok, zone_idx);
    load_all(&mut st);

    let (wx, wy, cw, ch) = ui::window_size(sys_port, CW, CH);
    let Some(mut win) = wm::Win::create(
        wm_port, wx as i32, wy as i32, cw as i32 + 2, ch as i32 + wm::FRAME_H,
        ui::l("时区日历", "Calendar"),
    ) else {
        sys::exit(3)
    };
    ui::set_layout(cw, ch, CW, CH);
    ui::init(sys_port);
    let mut accent = ui::accent();

    draw(&mut win, &st, accent);
    let mut last_sec: i64 = i64::MIN;

    loop {
        let mut redraw = false;
        let (now, ok) = current_utc();
        st.now_utc = now;
        st.rtc_ok = ok;
        let zone = cal::zone_at(st.zone_idx);
        st.today = cal::zoned_time(now, zone).date;

        while let Some(ev) = win.next_event() {
            match ev {
                wm::Ev::Close => {
                    win.destroy();
                    sys::exit(0);
                }
                wm::Ev::Key(k, _) => {
                    if handle_key(&mut st, k, now) {
                        win.destroy();
                        sys::exit(0);
                    }
                    redraw = true;
                }
                wm::Ev::Mouse(m)
                    if m.kind == wm::MOUSE_DOWN && m.button == wm::BUTTON_LEFT =>
                {
                    handle_click(&mut st, m.x, m.y, now);
                    redraw = true;
                }
                _ => {}
            }
        }
        if ui::poll(sys_port) {
            accent = ui::accent();
            redraw = true;
        }
        let sec = now.div_euclid(1);
        if sec != last_sec {
            last_sec = sec;
            redraw = true;
            check_rings(&mut st, now);
        }
        if redraw {
            draw(&mut win, &st, accent);
        }
        sys::sleep_ticks(2);
    }
}
