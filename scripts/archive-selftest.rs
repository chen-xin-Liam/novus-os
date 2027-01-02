//! Host-side regression test for the built-in archive readers
//! (`apps/src/archive.rs`: ZIP, tar/tar.gz, 7z and RAR4/RAR5).
//!
//! Compile and run via scripts/archive-selftest.sh.  The fixtures are small
//! real archives produced by Python's zipfile/tarfile and the libarchive
//! test suite, embedded as base64 in archive-selftest-fixtures.rs.

#[path = "../apps/src/archive.rs"]
mod archive;

#[path = "archive-selftest-fixtures.rs"]
mod fixtures;

use archive::{ArchiveError, ExtractSink, Kind, ListSink};

fn b64(s: &str) -> Vec<u8> {
    let mut out = Vec::with_capacity(s.len() / 4 * 3);
    let val = |c: u8| -> Option<u8> {
        match c {
            b'A'..=b'Z' => Some(c - b'A'),
            b'a'..=b'z' => Some(c - b'a' + 26),
            b'0'..=b'9' => Some(c - b'0' + 52),
            b'+' => Some(62),
            b'/' => Some(63),
            _ => None,
        }
    };
    let mut acc: u32 = 0;
    let mut bits = 0u32;
    for &c in s.as_bytes() {
        if let Some(v) = val(c) {
            acc = (acc << 6) | v as u32;
            bits += 6;
            if bits >= 8 {
                bits -= 8;
                out.push((acc >> bits) as u8);
            }
        }
    }
    out
}

struct Runner {
    checks: u32,
    fails: u32,
}

impl Runner {
    fn new() -> Runner {
        Runner { checks: 0, fails: 0 }
    }
    fn ok(&mut self, name: &str, cond: bool) {
        self.checks += 1;
        if !cond {
            self.fails += 1;
            println!("  FAIL {}", name);
        }
    }
    fn eq<T: PartialEq + core::fmt::Debug>(&mut self, name: &str, got: T, want: T) {
        self.checks += 1;
        if got != want {
            self.fails += 1;
            println!("  FAIL {}: got {:?} want {:?}", name, got, want);
        }
    }
}

struct ListRec {
    name: String,
    size: u64,
    packed: u64,
    is_dir: bool,
}

struct ListCap(Vec<ListRec>);

impl ListSink for ListCap {
    fn entry(&mut self, path: &[u8], size: u64, packed: u64, is_dir: bool) {
        self.0.push(ListRec {
            name: String::from_utf8_lossy(path).into_owned(),
            size,
            packed,
            is_dir,
        });
    }
}

struct ExtRec {
    name: String,
    data: Vec<u8>,
    is_dir: bool,
    crc: u32,
}

struct ExtCap {
    done: Vec<ExtRec>,
    cur_name: String,
    cur_is_dir: bool,
    cur: Vec<u8>,
    cur_crc: u32,
    active: bool,
}

impl ExtCap {
    fn new() -> ExtCap {
        ExtCap {
            done: Vec::new(),
            cur_name: String::new(),
            cur_is_dir: false,
            cur: Vec::new(),
            cur_crc: 0,
            active: false,
        }
    }
}

impl ExtractSink for ExtCap {
    fn begin(&mut self, path: &[u8], _size: u64, is_dir: bool) -> Result<bool, ArchiveError> {
        self.cur_name = String::from_utf8_lossy(path).into_owned();
        self.cur_is_dir = is_dir;
        self.cur.clear();
        self.cur_crc = 0;
        self.active = true;
        Ok(true)
    }
    fn data(&mut self, data: &[u8]) -> Result<(), ArchiveError> {
        self.cur.extend_from_slice(data);
        self.cur_crc = archive::crc32_update(self.cur_crc, data);
        Ok(())
    }
    fn end(&mut self, _ok: bool) {
        if self.active {
            self.done.push(ExtRec {
                name: core::mem::take(&mut self.cur_name),
                data: core::mem::take(&mut self.cur),
                is_dir: self.cur_is_dir,
                crc: self.cur_crc,
            });
            self.active = false;
        }
    }
}

fn list_of(bytes: &[u8], kind: Kind) -> Result<Vec<ListRec>, ArchiveError> {
    let mut cap = ListCap(Vec::new());
    archive::list(&bytes, kind, &mut cap)?;
    Ok(cap.0)
}

fn extract_of(bytes: &[u8], kind: Kind, dict: &mut [u8]) -> Result<Vec<ExtRec>, ArchiveError> {
    let mut cap = ExtCap::new();
    archive::extract(&bytes, kind, dict, &mut cap)?;
    Ok(cap.done)
}

fn find<'a>(v: &'a [ExtRec], name: &str) -> Option<&'a ExtRec> {
    v.iter().find(|e| e.name == name)
}

fn main() {
    let mut r = Runner::new();
    let mut dict = vec![0u8; 16 * 1024 * 1024];

    /* CRC32 standard check value. */
    r.eq("crc32 123456789", archive::crc32(b"123456789"), 0xcbf4_3926);

    /* Path sanitisation: traversal and drive/stream names rejected. */
    let mut out = [0u8; 64];
    r.ok("sanitize .. rejected", archive::sanitize_path(b"../etc/passwd", &mut out, false).is_none());
    r.ok("sanitize a/../b rejected", archive::sanitize_path(b"a/../b", &mut out, false).is_none());
    r.ok("sanitize drive rejected", archive::sanitize_path(b"C:evil", &mut out, false).is_none());
    let n = archive::sanitize_path(b"/a//b/./c", &mut out, false).unwrap_or(0);
    r.eq("sanitize normalise", &out[..n], b"a/b/c".as_slice());
    let n = archive::sanitize_path(b"x\\y\\z", &mut out, false).unwrap_or(0);
    r.eq("sanitize backslash", &out[..n], b"x/y/z".as_slice());
    let n = archive::sanitize_path(b"dir/", &mut out, true).unwrap_or(0);
    r.eq("sanitize dir trailing", &out[..n], b"dir/".as_slice());
    r.ok("sanitize only dots empty", archive::sanitize_path(b"./", &mut out, true).is_none());

    /* Magic detection. */
    let zip = b64(fixtures::ZIP);
    let targz = b64(fixtures::TARGZ);
    let sevenz = b64(fixtures::SEVENZ);
    let rar5 = b64(fixtures::RAR5);
    let rar4 = b64(fixtures::RAR4);
    r.eq("detect zip", archive::detect(&&zip[..], None), Some(Kind::Zip));
    r.eq("detect targz", archive::detect(&&targz[..], None), Some(Kind::TarGz));
    r.eq("detect 7z", archive::detect(&&sevenz[..], None), Some(Kind::SevenZ));
    r.eq("detect rar5", archive::detect(&&rar5[..], None), Some(Kind::Rar));
    r.eq("detect rar4", archive::detect(&&rar4[..], None), Some(Kind::Rar));
    r.eq("detect ext tar", archive::detect(&&b"plain"[..], Some("a.tar")), Some(Kind::TarGz));
    r.eq("detect unknown", archive::detect(&&b"plain"[..], Some("a.bin")), None);

    /* ZIP: listing + full extraction. */
    match list_of(&zip, Kind::Zip) {
        Ok(l) => {
            r.eq("zip list count", l.len(), 5);
            r.eq("zip first name", l.get(0).map(|e| e.name.as_str()), Some("hello.txt"));
            r.eq("zip nested size", l.get(1).map(|e| e.size), Some(5120));
            r.ok("zip emptydir dir", l.get(4).map(|e| e.is_dir) == Some(true));
        }
        Err(e) => { r.ok("zip list ok", false); println!("    {:?}", e); }
    }
    match extract_of(&zip, Kind::Zip, &mut dict) {
        Ok(v) => {
            r.eq("zip extract count", v.len(), 5);
            r.eq("zip hello", find(&v, "hello.txt").map(|e| e.data.clone()), Some(b"hello novus archive\n".to_vec()));
            let want: Vec<u8> = (0u8..=255).cycle().take(5120).collect();
            r.eq("zip nested", find(&v, "dir/nested.bin").map(|e| e.data.clone()), Some(want));
            r.eq("zip empty", find(&v, "dir/empty.txt").map(|e| e.data.len()), Some(0));
            let long = format!("long_{}.txt", "x".repeat(80));
            r.eq("zip long", find(&v, &long).map(|e| e.data.clone()), Some(b"long name\n".to_vec()));
            r.ok("zip emptydir", find(&v, "emptydir/").map(|e| e.is_dir) == Some(true));
        }
        Err(e) => { r.ok("zip extract ok", false); println!("    {:?}", e); }
    }
    r.ok("zip truncated rejected", extract_of(&zip[..zip.len() / 2], Kind::Zip, &mut dict).is_err());

    /* tar.gz: listing + full extraction (gzip -> tar). */
    match list_of(&targz, Kind::TarGz) {
        Ok(l) => {
            r.eq("targz list count", l.len(), 5);
            r.eq("targz nested size", l.get(1).map(|e| e.size), Some(5120));
        }
        Err(e) => { r.ok("targz list ok", false); println!("    {:?}", e); }
    }
    match extract_of(&targz, Kind::TarGz, &mut dict) {
        Ok(v) => {
            r.eq("targz extract count", v.len(), 5);
            r.eq("targz hello", find(&v, "hello.txt").map(|e| e.data.clone()), Some(b"hello novus archive\n".to_vec()));
            let want: Vec<u8> = (0u8..=255).cycle().take(5120).collect();
            r.eq("targz nested", find(&v, "dir/nested.bin").map(|e| e.data.clone()), Some(want));
        }
        Err(e) => { r.ok("targz extract ok", false); println!("    {:?}", e); }
    }

    /* 7z LZMA2. */
    match list_of(&sevenz, Kind::SevenZ) {
        Ok(l) => {
            r.eq("7z list count", l.len(), 1);
            r.eq("7z list name", l.get(0).map(|e| e.name.as_str()), Some("file1"));
            r.eq("7z list size", l.get(0).map(|e| e.size), Some(2844));
        }
        Err(e) => { r.ok("7z list ok", false); println!("    {:?}", e); }
    }
    match extract_of(&sevenz, Kind::SevenZ, &mut dict) {
        Ok(v) => {
            r.eq("7z extract count", v.len(), 1);
            r.eq("7z len", v.get(0).map(|e| e.data.len()), Some(2844));
            r.eq("7z crc", v.get(0).map(|e| e.crc), Some(0xddfc_1ce5));
        }
        Err(e) => { r.ok("7z extract ok", false); println!("    {:?}", e); }
    }

    /* RAR5 (compressed). */
    match list_of(&rar5, Kind::Rar) {
        Ok(l) => {
            r.eq("rar5 list count", l.len(), 1);
            r.eq("rar5 list name", l.get(0).map(|e| e.name.as_str()), Some("test.bin"));
            r.eq("rar5 list size", l.get(0).map(|e| e.size), Some(1200));
        }
        Err(e) => { r.ok("rar5 list ok", false); println!("    {:?}", e); }
    }
    match extract_of(&rar5, Kind::Rar, &mut dict) {
        Ok(v) => {
            r.eq("rar5 extract count", v.len(), 1);
            r.eq("rar5 len", v.get(0).map(|e| e.data.len()), Some(1200));
            r.eq("rar5 crc", v.get(0).map(|e| e.crc), Some(0x7cca_70cd));
        }
        Err(e) => { r.ok("rar5 extract ok", false); println!("    {:?}", e); }
    }

    /* RAR4 LZSS + lowdist reset. */
    match list_of(&rar4, Kind::Rar) {
        Ok(l) => {
            r.eq("rar4 list count", l.len(), 1);
            r.eq("rar4 list name", l.get(0).map(|e| e.name.as_str()), Some("lowdist-reset.bin"));
            r.eq("rar4 list size", l.get(0).map(|e| e.size), Some(64));
        }
        Err(e) => { r.ok("rar4 list ok", false); println!("    {:?}", e); }
    }
    match extract_of(&rar4, Kind::Rar, &mut dict) {
        Ok(v) => {
            r.eq("rar4 extract count", v.len(), 1);
            r.eq("rar4 len", v.get(0).map(|e| e.data.len()), Some(64));
            r.eq("rar4 crc", v.get(0).map(|e| e.crc), Some(0x6ff8_38dc));
        }
        Err(e) => { r.ok("rar4 extract ok", false); println!("    {:?}", e); }
    }

    println!(
        "archive-selftest: {} checks, {} failures, {} PASS",
        r.checks,
        r.fails,
        r.checks - r.fails
    );
    if r.fails != 0 {
        std::process::exit(1);
    }
}
