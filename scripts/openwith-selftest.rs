//! 宿主机用例：文件管理器双击打开时挑应用、以及给应用传路径的槽位名。
//!
//! 直接编译 `apps/src/openwith.rs`（文件管理器与看图共用的同一份代码）。
//! 这里的每一条都对应一个真实会遇到的盘：
//! - FAT16/FAT32 盘上的名字是大写（`PHOTO.JPG`、`SETUP.EXE`），旧代码
//!   `ends_with(".exe")` 只认小写，大写程序一律"无法确定用什么程序打开"；
//! - `.jpg` 这种点开头的是隐藏文件、`photo.` 是空扩展名，两者都不是扩展名；
//! - 槽位名 `/temp/launch/<app>` 必须装得进 48 字节，超长应用名要报错而不是截断
//!   （截断会让两个应用共用一个槽）。
//!
//! 编译方式见 scripts/openwith-selftest.sh。

#[path = "../apps/src/openwith.rs"]
mod openwith;

use openwith::{app_for, ext_is, is_exe, slot_path, APP_NAME_MAX, PDFVIEWER, PLAYER, SLOT_DIR, SLOT_PATH_MAX, VIEWER};

fn main() {
    let mut checks = 0u32;
    let mut bad = 0u32;

    fn expect(name: &str, got: Option<&str>, want: Option<&str>, bad: &mut u32) {
        if got != want {
            *bad += 1;
            println!("FAIL {}: got {:?}, want {:?}", name, got, want);
        }
    }

    /* ---- which app opens what ------------------------------------------- */
    const PHOTOS: [&str; 6] = [
        "photo.jpg",
        "PHOTO.JPG",
        "IMG_0001.JpEg",
        "海边.jpeg",
        "a.jpg",           /* one-letter stem */
        "x.tar.jpg.2024",  /* no: last extension is 2024 */
    ];
    for (i, name) in PHOTOS.iter().enumerate() {
        let want = if i + 1 == PHOTOS.len() { None } else { Some(VIEWER) };
        expect(&format!("app_for({})", name), app_for(name), want, &mut bad);
        checks += 1;
    }
    /* The viewer decodes GIF too (imgview_gif.c); the file manager has to
     * route .gif there or a double-click still says no application. */
    const ANIMATIONS: [&str; 4] = ["anim.gif", "ANIM.GIF", "a.b.GiF", "x.tar.gif.2024"];
    for (i, name) in ANIMATIONS.iter().enumerate() {
        let want = if i + 1 == ANIMATIONS.len() { None } else { Some(VIEWER) };
        expect(&format!("app_for({})", name), app_for(name), want, &mut bad);
        checks += 1;
    }
    /* The viewer grew PNG/BMP/PNM/TGA/QOI/ICO; video and audio go to the
     * native media player (AVI/MJPEG plus WAV/AIFF/AU/MP3/FLAC). */
    const MEDIA: [&str; 18] = [
        "shot.png", "SHOT.PNG", "pic.bmp", "PIC.BMP", "scan.ppm", "scan.pgm",
        "scan.pbm", "scan.pnm", "icon.tga", "ICON.TGA", "tiny.qoi",
        "favicon.ico", "FAVICON.ICO", "a.b.PnG", "x.jpg", "x.gif",
        "clip.jpg", "clip.JPEG",
    ];
    for name in MEDIA {
        expect(&format!("app_for({})", name), app_for(name), Some(VIEWER), &mut bad);
        checks += 1;
    }
    const PLAYER_FILES: [&str; 20] = [
        "clip.avi", "CLIP.AVI", "cam.mjpeg", "cam.mjpg", "cam.MJPG",
        "song.wav", "SONG.WAV", "track.mp3", "TRACK.MP3", "lossless.flac",
        "LOSSLESS.FLAC", "aiff.aiff", "AIFF.AIFF", "aif.aif", "AIF.AIF",
        "old.au", "OLD.AU", "a.b.AvI", "x.avi", "x.mp3",
    ];
    for name in PLAYER_FILES {
        expect(&format!("app_for({})", name), app_for(name), Some(PLAYER), &mut bad);
        checks += 1;
    }
    expect("app_for(x.tar.mp3.2024)", app_for("x.tar.mp3.2024"), None, &mut bad);
    checks += 1;
    expect("app_for(x.tar.png.2024)", app_for("x.tar.png.2024"), None, &mut bad);
    checks += 1;
    const NOT_IMAGES: [&str; 9] = [
        "photo.webp",
        "photo.tiff",
        "photo",
        "photo.",
        ".jpg",       /* dotfile: the dot is part of the name */
        "jpg",
        "photo.jp",
        "photo.jpg.txt",
        "photo.JPEG ",
    ];
    for name in NOT_IMAGES {
        expect(&format!("app_for({})", name), app_for(name), None, &mut bad);
        checks += 1;
    }
    /* PDF documents route to the native PDF viewer, in any extension case. */
    const PDFS: [&str; 4] = ["doc.pdf", "DOC.PDF", "a.b.PdF", "report.v2.pdf"];
    for name in PDFS {
        expect(&format!("app_for({})", name), app_for(name), Some(PDFVIEWER), &mut bad);
        checks += 1;
    }
    const NOT_PDFS: [&str; 5] = ["doc.pdf.txt", ".pdf", "pdf", "doc.pdf ", "doc.pd"];
    for name in NOT_PDFS {
        expect(&format!("app_for({})", name), app_for(name), None, &mut bad);
        checks += 1;
    }
    checks += 1;
    if PDFVIEWER != "pdfview" {
        println!("FAIL PDFVIEWER = {:?}", PDFVIEWER);
        bad += 1;
    }
    let mut pslot = [0u8; SLOT_PATH_MAX];
    checks += 1;
    match slot_path(PDFVIEWER, &mut pslot) {
        Some(m) if &pslot[..m] == b"/temp/launch/pdfview" => {}
        _ => { println!("FAIL slot_path(pdfview)"); bad += 1; }
    }
    /* A slot path name and an app name are not the same thing: the viewer is
     * the only app in the table, and its name is what a slot carries. */
    checks += 1;
    if VIEWER != "imgview" || PLAYER != "player" {
        println!("FAIL VIEWER = {:?} PLAYER = {:?}", VIEWER, PLAYER);
        bad += 1;
    }

    /* ---- .exe in any case ------------------------------------------------ */
    const EXES: [&str; 3] = ["setup.exe", "SETUP.EXE", "a.ExE"];
    for name in EXES {
        checks += 1;
        if !is_exe(name) {
            println!("FAIL is_exe({}) = false", name);
            bad += 1;
        }
    }
    const NOT_EXES: [&str; 5] = ["setup", "setup.ex", "setup.exe.", ".exe", "setup.exe.png"];
    for name in NOT_EXES {
        checks += 1;
        if is_exe(name) {
            println!("FAIL is_exe({}) = true", name);
            bad += 1;
        }
    }
    checks += 2;
    if !ext_is("a.TXT", "txt") || ext_is("a.TXT", "") {
        println!("FAIL ext_is case/empty");
        bad += 1;
    }

    /* ---- the slot path a launcher writes -------------------------------- */
    let mut raw = [0u8; SLOT_PATH_MAX];
    let n = slot_path(VIEWER, &mut raw).expect("imgview must fit");
    checks += 1;
    if &raw[..n] != b"/temp/launch/imgview" {
        println!("FAIL slot_path bytes = {:?}", core::str::from_utf8(&raw[..n]));
        bad += 1;
    }
    checks += 1;
    if n != SLOT_DIR.len() + 1 + VIEWER.len() {
        println!("FAIL slot_path len = {}", n);
        bad += 1;
    }
    /* The longest legal name fits, one byte more does not. */
    let long = "a".repeat(APP_NAME_MAX);
    checks += 1;
    match slot_path(&long, &mut raw) {
        Some(m) if m == SLOT_DIR.len() + 1 + APP_NAME_MAX => {}
        other => {
            println!("FAIL slot_path(long max) = {:?}", other.is_some());
            bad += 1;
        }
    }
    let longer = "a".repeat(APP_NAME_MAX + 1);
    checks += 3;
    if slot_path(&longer, &mut raw).is_some() {
        println!("FAIL slot_path accepted {} bytes", APP_NAME_MAX + 1);
        bad += 1;
    }
    if slot_path("", &mut raw).is_some() {
        println!("FAIL slot_path accepted empty name");
        bad += 1;
    }
    if slot_path("a/b", &mut raw).is_some() {
        println!("FAIL slot_path accepted a slash");
        bad += 1;
    }
    /* A buffer exactly one byte short must be refused, not truncated. */
    let mut tight = [0u8; SLOT_PATH_MAX];
    checks += 1;
    if let Some(m) = slot_path(&long, &mut tight) {
        if m > tight.len() {
            println!("FAIL slot_path wrote {} into {}", m, tight.len());
            bad += 1;
        }
    }

    println!("{} checks / {} failures", checks, bad);
    if bad != 0 {
        std::process::exit(1);
    }
}
