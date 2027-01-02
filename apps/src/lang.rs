//! UI language for the built-in applications (M11).
//!
//! The kernel owns the switch (`SYSINFO_REQ_LANG`); every app keeps a
//! local copy and polls the version about once a second, the same rhythm
//! the theme uses. Strings are inline pairs - `l("磁盘", "Disk")` - so a
//! translation is reviewed where it is drawn and a missing one is visible
//! as English or Chinese, never as an id. Additional language packs
//! (ja-JP, zh-TW) are loaded from the same generated registry the kernel
//! renderer uses, so layout maths and pixels agree for every pack.

use core::sync::atomic::{AtomicU32, Ordering};

use crate::sinfo;

static LANG: AtomicU32 = AtomicU32::new(0);
static VERSION: AtomicU32 = AtomicU32::new(1);
static POLL: AtomicU32 = AtomicU32::new(0);

pub const ZH: u32 = 0;
pub const EN: u32 = 1;
pub const JA: u32 = 2;
pub const ZH_TW: u32 = 3;

pub fn l(zh: &'static str, en: &'static str) -> &'static str {
    match LANG.load(Ordering::Relaxed) {
        ZH => zh,
        EN => en,
        cur => crate::lang_dict::lookup_in(cur, zh).unwrap_or(en),
    }
}

/// Translate a Chinese source string through the generated registry
/// (active pack, then en-US, then the source). The kernel renderer uses
/// the same fallback chain, so layout maths and pixels agree.
pub fn tr<'a>(s: &'a str) -> &'a str {
    crate::lang_dict::translate(LANG.load(Ordering::Relaxed), s)
}

pub fn is_en() -> bool {
    LANG.load(Ordering::Relaxed) == EN
}

pub fn get() -> u32 {
    LANG.load(Ordering::Relaxed)
}

pub fn pack_count() -> usize {
    crate::lang_dict::pack_count()
}

/// Native display name of a pack ("简体中文", "English", "日本語", ...).
pub fn pack_native(index: usize) -> &'static str {
    match crate::lang_dict::pack(index) {
        Some(p) => p.native,
        None => "",
    }
}

pub fn set(lang: u32) {
    if (lang as usize) < crate::lang_dict::pack_count()
        && lang != LANG.load(Ordering::Relaxed)
    {
        LANG.store(lang, Ordering::Relaxed);
        VERSION.fetch_add(1, Ordering::Relaxed);
    }
}

pub fn version() -> u32 {
    VERSION.load(Ordering::Relaxed)
}

/// Adopt the kernel state before the first frame.
pub fn init(sys_port: u64) {
    if let Some(v) = sinfo::lang(sys_port) {
        set(v.lang);
    }
}

/// Cheap poll: returns true when the language changed.
pub fn poll(sys_port: u64) -> bool {
    if POLL.fetch_add(1, Ordering::Relaxed) % 60 != 0 {
        return false;
    }
    let Some(v) = sinfo::lang_now(sys_port) else { return false };
    if v.version == VERSION.load(Ordering::Relaxed) {
        return false;
    }
    set(v.lang);
    true
}
