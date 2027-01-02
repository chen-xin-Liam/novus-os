//! Which built-in app opens a file, and where a launcher leaves its argument.
//!
//! The kernel's spawn ABI carries an app name and nothing else (novusd_proto.rs
//! hits the same wall on the daemon side), so "open this photo" is two halves:
//! this module answers *which* app should get it, and launch.rs hands that app
//! the path through a small file under /temp/launch.
//!
//! The viewer (now a still/animation/video media player) decodes JPEG, GIF,
//! PNG, BMP, PNM, TGA, QOI, ICO and MJPEG/AVI; only extensions the built-in
//! decoders actually implement are listed, because inventing an association
//! would only open a window that says "cannot decode". The extension
//! match is ASCII case-insensitive because a FAT16/FAT32 stick from Windows
//! stores names upper-case: its `SETUP.EXE` used to fall through to
//! "no program for this file" while `setup.exe` ran.

/// The image viewer (apps/src/bin/imgview.rs).
pub const VIEWER: &str = "imgview";
/// The native media player (apps/src/bin/player.rs).
pub const PLAYER: &str = "player";
/// The native PDF viewer (apps/src/bin/pdfview.rs).
pub const PDFVIEWER: &str = "pdfview";
/// Slots live here; the directory is created on first use.
pub const SLOT_DIR: &str = "/temp/launch";
/// "/temp/launch/" (13) + name (<=24) + NUL-free: 48 is enough for both.
pub const SLOT_PATH_MAX: usize = 48;
/// Longest app name a slot can hold.
pub const APP_NAME_MAX: usize = 24;

/// True when `name`'s last extension is `want`, ignoring ASCII case. A leading
/// dot is part of the name, not a separator (`.jpg` is a dotfile, and
/// `photo.` has an empty extension), so neither counts as one.
pub fn ext_is(name: &str, want: &str) -> bool {
    let Some(dot) = name.rfind('.') else { return false };
    if dot == 0 || dot + 1 == name.len() || want.is_empty() {
        return false;
    }
    name.as_bytes()[dot + 1..].eq_ignore_ascii_case(want.as_bytes())
}

/// True for a PE image name: `.exe` in any ASCII case.
pub fn is_exe(name: &str) -> bool {
    ext_is(name, "exe")
}

/// The app that opens `name`, or None when nothing built in can.
pub fn app_for(name: &str) -> Option<&'static str> {
    if ext_is(name, "pdf") {
        return Some(PDFVIEWER);
    }
    const MEDIA_EXTS: [&str; 13] = [
        "jpg", "jpeg", "gif", "png", "bmp", "ppm", "pgm", "pbm", "pnm",
        "tga", "qoi", "ico", "jpe",
    ];
    for ext in MEDIA_EXTS {
        if ext_is(name, ext) {
            return Some(VIEWER);
        }
    }
    const PLAYER_EXTS: [&str; 9] = [
        "avi", "mjpeg", "mjpg",
        "wav", "mp3", "flac", "aiff", "aif", "au",
    ];
    for ext in PLAYER_EXTS {
        if ext_is(name, ext) {
            return Some(PLAYER);
        }
    }
    None
}

/// Write "/temp/launch/<app>" into `out` and return its length, or None when
/// the name cannot be a slot (empty, a path separator inside it, or too long
/// for SLOT_PATH_MAX).
pub fn slot_path(app: &str, out: &mut [u8; SLOT_PATH_MAX]) -> Option<usize> {
    let a = app.as_bytes();

    if a.is_empty() || a.len() > APP_NAME_MAX || a.contains(&b'/') || a.contains(&0) {
        return None;
    }
    let head = SLOT_DIR.as_bytes();
    let n = head.len() + 1 + a.len();
    if n > out.len() {
        return None;
    }
    out[..head.len()].copy_from_slice(head);
    out[head.len()] = b'/';
    out[head.len() + 1..n].copy_from_slice(a);
    Some(n)
}
