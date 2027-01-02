//! `novus-pkg`, `novus-install` and `novus-remove`: software package manager
//! with dependency resolution, automatic repository pull and conflict hints.
//!
//! Repository sources are directories listed in
//! `/ProgramData/NovusApps/repo.conf` (`Repo=/path` lines; `file://` is
//! accepted) plus the default `/ProgramData/NovusApps/repo`. A source
//! directory is scanned for `*.nup` files: only the 64-byte header and the
//! manifest are read to build the catalog, the archive payload is pulled into
//! `/ProgramData/NovusApps/cache` only when a transaction actually needs it.
//!
//! Resolution and conflict reporting live in `crate::pkgdep` (pure logic,
//! shared with the host test). `.nup` extraction follows the frozen V1.0
//! layout: 64-byte header, manifest, 16-byte file table entries followed by
//! their path strings, then payload (stored or LZ4 block compressed).

use super::crypto;
use super::{Cmd, Sink, Stdin};
use crate::fs;
use crate::pkgdep::{
  self, Catalog, ConflictKind, ConflictReport, Dependency, InstalledPkg, PackageRec, Pin, Plan,
  SuggestionKind, Text, Version, MAX_NAME, MAX_PINS,
};
use crate::sys;

const PKGS_DIR: &str = "/ProgramData/NovusApps/packages";
const CACHE_DIR: &str = "/ProgramData/NovusApps/cache";
const REPO_CONF: &str = "/ProgramData/NovusApps/repo.conf";
const DEFAULT_REPO: &str = "/ProgramData/NovusApps/repo";
const MAX_SRC: usize = 4;
const SRC_LEN: usize = 220;
const MANIFEST_MAX: usize = 16384;
const MAX_NUP_FILES: usize = 64;
const PATH_CAP: usize = 256;
const DB_FILES_MAX: usize = 32;
const DB_TEXT_MAX: usize = 8192;
const MAX_LOCAL_ROOTS: usize = 8;

type PathStr = Text<255>;

static mut CAT: Catalog = Catalog::new();
static mut INSTALLED: [InstalledPkg; pkgdep::MAX_INSTALLED] = [InstalledPkg::empty(); pkgdep::MAX_INSTALLED];
static mut MANIFEST_BUF: [u8; MANIFEST_MAX] = [0; MANIFEST_MAX];
static mut TABLE_BUF: [u8; MAX_NUP_FILES * 16] = [0; MAX_NUP_FILES * 16];
static mut READ_BUF: [u8; 4096] = [0; 4096];
static mut HIST_BUF: [u8; 65536] = [0; 65536];
static mut DB_BUF: [u8; DB_TEXT_MAX] = [0; DB_TEXT_MAX];

#[derive(Clone, Copy)]
struct NupPath {
  path: [u8; PATH_CAP],
  path_len: u16,
  file_offset: u32,
  file_size: u32,
  original_size: u32,
  compress: u8,
}

impl NupPath {
  const fn new() -> Self {
    NupPath {
      path: [0; PATH_CAP],
      path_len: 0,
      file_offset: 0,
      file_size: 0,
      original_size: 0,
      compress: 0,
    }
  }

  fn as_str(&self) -> &str {
    core::str::from_utf8(&self.path[..self.path_len as usize]).unwrap_or("")
  }
}

static mut NUP_PATHS: [NupPath; MAX_NUP_FILES] = [NupPath::new(); MAX_NUP_FILES];

#[derive(Clone, Copy)]
struct Header {
  flags: u16,
  manifest_off: u32,
  manifest_len: u32,
  table_off: u32,
  file_count: u16,
  total_uncompressed: u32,
  sig_off: u32,
  sig_len: u32,
}

fn puts(out: &mut dyn Sink, s: &str) {
  out.write(s.as_bytes());
}

fn putb(out: &mut dyn Sink, b: &[u8]) {
  out.write(b);
}

fn putc(out: &mut dyn Sink, c: u8) {
  out.write(&[c]);
}

fn put_dec(out: &mut dyn Sink, mut v: u64) {
  let mut tmp = [0u8; 20];
  let mut n = 0usize;
  if v == 0 {
    putc(out, b'0');
    return;
  }
  while v > 0 {
    tmp[n] = b'0' + (v % 10) as u8;
    n += 1;
    v /= 10;
  }
  while n > 0 {
    n -= 1;
    putc(out, tmp[n]);
  }
}

fn put_pad2(out: &mut dyn Sink, v: u32) {
  if v < 10 {
    putc(out, b'0');
  }
  put_dec(out, v as u64);
}

fn put_cons(out: &mut dyn Sink, c: &pkgdep::Constraint) {
  if c.op != pkgdep::CondOp::Any {
    puts(out, c.op_str());
    puts(out, c.ver.as_str());
  } else {
    putc(out, b'*');
  }
}

fn err_line(out: &mut dyn Sink, msg: &str) {
  puts(out, "novus-pkg: ");
  puts(out, msg);
  putc(out, b'\n');
}

fn arg_str<'a>(cmd: &'a Cmd, i: usize) -> Option<&'a str> {
  cmd.argv.get(i).and_then(|b| core::str::from_utf8(b).ok())
}

fn rd16(b: &[u8], o: usize) -> u16 {
  (b[o] as u16) | ((b[o + 1] as u16) << 8)
}

fn rd32(b: &[u8], o: usize) -> u32 {
  rd16(b, o) as u32 | ((rd16(b, o + 2) as u32) << 16)
}

fn read_exact_at(fd: u64, mut off: u64, mut buf: &mut [u8]) -> Result<(), &'static str> {
  while !buf.is_empty() {
    let n = fs::pread(fd, buf, off as i64);
    if n <= 0 {
      return Err("读取安装包失败");
    }
    let n = n as usize;
    off += n as u64;
    buf = &mut buf[n..];
  }
  Ok(())
}

fn parse_header(buf: &[u8; 64], file_size: u64) -> Result<Header, &'static str> {
  if &buf[0..4] != b"NUP!" {
    return Err("不是有效的 NUP 安装包（魔数不符）");
  }
  if rd16(buf, 4) != 1 {
    return Err("不支持的 NUP 格式版本");
  }
  let flags = rd16(buf, 6);
  if flags & !0x0007 != 0 {
    return Err("NUP 头部保留标志位非零");
  }
  let h = Header {
    flags,
    manifest_off: rd32(buf, 8),
    manifest_len: rd32(buf, 12),
    table_off: rd32(buf, 16),
    file_count: rd16(buf, 20),
    total_uncompressed: rd32(buf, 24),
    sig_off: rd32(buf, 28),
    sig_len: rd32(buf, 32),
  };
  if h.manifest_len == 0
    || h.manifest_len as usize > MANIFEST_MAX
    || h.manifest_off as u64 + h.manifest_len as u64 > file_size
  {
    return Err("NUP 清单区越界");
  }
  if h.file_count as usize > MAX_NUP_FILES
    || h.table_off as u64 + (h.file_count as u64) * 16 > file_size
  {
    return Err("NUP 文件表越界");
  }
  if h.flags & 0x0001 != 0 {
    if h.sig_len != 64
      || h.sig_off < 64
      || h.sig_off as u64 + 64 > file_size
    {
      return Err("NUP 签名区无效");
    }
  } else if h.sig_off != 0 || h.sig_len != 0 {
    return Err("NUP 签名标志与签名区不一致");
  }
  Ok(h)
}

fn inspect_nup_fd(fd: u64, size: u64) -> Result<(Header, PackageRec), &'static str> {
  let mut hdr = [0u8; 64];
  read_exact_at(fd, 0, &mut hdr)?;
  let h = parse_header(&hdr, size)?;
  let mlen = h.manifest_len as usize;
  let mbuf = unsafe { &mut *core::ptr::addr_of_mut!(MANIFEST_BUF) };
  read_exact_at(fd, h.manifest_off as u64, &mut mbuf[..mlen])?;
  let text = core::str::from_utf8(&mbuf[..mlen]).map_err(|_| "NUP 清单不是有效 UTF-8")?;
  let rec = pkgdep::parse_manifest(text).ok_or("NUP 清单格式无效")?;
  Ok((h, rec))
}

fn verify_signature(fd: u64, h: &Header) -> Result<(), &'static str> {
  if h.flags & 0x0001 == 0 {
    return Ok(());
  }
  let mut sha = crypto::sha256::Sha256::new();
  let mut off = 0u64;
  let end = h.sig_off as u64;
  let buf = unsafe { &mut *core::ptr::addr_of_mut!(READ_BUF) };
  while off < end {
    let want = core::cmp::min(buf.len() as u64, end - off) as usize;
    read_exact_at(fd, off, &mut buf[..want])?;
    sha.update(&buf[..want]);
    off += want as u64;
  }
  let digest = sha.finish();
  let mut sig = [0u8; 64];
  read_exact_at(fd, h.sig_off as u64, &mut sig)?;
  let key = super::update::update_pubkey().ok_or("发布公钥无效")?;
  if !crypto::ed25519::ed25519_verify(&sig, &digest, &key) {
    return Err("Ed25519 签名校验失败");
  }
  Ok(())
}

fn valid_install_path(p: &str) -> bool {
  if !p.starts_with('/') || p.len() >= PATH_CAP || p.as_bytes().contains(&0) {
    return false;
  }
  if p == "/" {
    return false;
  }
  // No ".." or "." components and no empty interior component.
  let mut iter = p[1..].split('/');
  for comp in &mut iter {
    if comp.is_empty() || comp == "." || comp == ".." {
      return false;
    }
  }
  // The package database itself must never be writable by a package.
  if p == PKGS_DIR || p.starts_with("/ProgramData/NovusApps/packages/") {
    return false;
  }
  true
}

fn parse_nup_paths(fd: u64, size: u64, h: &Header) -> Result<(), &'static str> {
  let count = h.file_count as usize;
  let table_len = count * 16;
  let table = unsafe { &mut *core::ptr::addr_of_mut!(TABLE_BUF) };
  read_exact_at(fd, h.table_off as u64, &mut table[..table_len])?;
  let mut path_off = h.table_off as u64 + table_len as u64;
  let paths = unsafe { &mut *core::ptr::addr_of_mut!(NUP_PATHS) };
  for i in 0..count {
    let e = &table[i * 16..i * 16 + 16];
    let file_offset = rd32(e, 0);
    let file_size = rd32(e, 4);
    let original_size = rd32(e, 8);
    let path_len = rd16(e, 12) as usize;
    let compress = e[14];
    if file_offset as u64 + file_size as u64 > size {
      return Err("NUP 文件数据越界");
    }
    if path_len == 0 || path_len >= PATH_CAP {
      return Err("NUP 文件路径长度无效");
    }
    if path_off + path_len as u64 > size {
      return Err("NUP 文件路径表越界");
    }
    let mut pb = [0u8; PATH_CAP];
    read_exact_at(fd, path_off, &mut pb[..path_len])?;
    path_off += path_len as u64;
    let mut plen = path_len;
    while plen > 0 && pb[plen - 1] == 0 {
      plen -= 1;
    }
    let pstr = core::str::from_utf8(&pb[..plen]).map_err(|_| "NUP 文件路径不是有效 UTF-8")?;
    if !valid_install_path(pstr) {
      return Err("NUP 文件目标路径非法");
    }
    for j in 0..i {
      if paths[j].path_len as usize == plen && &paths[j].path[..plen] == &pb[..plen] {
        return Err("NUP 包内存在重复目标路径");
      }
    }
    paths[i] = NupPath {
      path: pb,
      path_len: plen as u16,
      file_offset,
      file_size,
      original_size,
      compress,
    };
  }
  Ok(())
}

fn ensure_dir(path: &str) -> bool {
  if path.is_empty() || path == "/" {
    return true;
  }
  if let Some(st) = fs::stat(path) {
    return st.mode == fs::MODE_DIR;
  }
  let b = path.as_bytes();
  if b.len() >= PATH_CAP {
    return false;
  }
  let mut buf = [0u8; PATH_CAP];
  buf[..b.len()].copy_from_slice(b);
  for i in 1..b.len() {
    if b[i] == b'/' {
      if let Ok(prefix) = core::str::from_utf8(&buf[..i]) {
        if fs::stat(prefix).is_none() {
          if fs::mkdir_code(prefix) != 0 && fs::stat(prefix).is_none() {
            return false;
          }
        }
      }
    }
  }
  if fs::stat(path).is_some() {
    return fs::stat(path).map_or(false, |s| s.mode == fs::MODE_DIR);
  }
  let rc = fs::mkdir_code(path);
  rc == 0 || (rc == sys::SVC_EEXIST && fs::stat(path).is_some())
}

fn ensure_parent(path: &str) -> bool {
  match path.rfind('/') {
    Some(0) => true,
    Some(i) => ensure_dir(&path[..i]),
    None => false,
  }
}

fn join_path(dir: &str, name: &str) -> Option<PathStr> {
  if name.is_empty() || name.contains('/') {
    return None;
  }
  let need_slash = !dir.ends_with('/');
  let len = dir.len() + usize::from(need_slash) + name.len();
  if len >= PATH_CAP {
    return None;
  }
  let mut buf = [0u8; PATH_CAP];
  buf[..dir.len()].copy_from_slice(dir.as_bytes());
  let mut p = dir.len();
  if need_slash {
    buf[p] = b'/';
    p += 1;
  }
  buf[p..p + name.len()].copy_from_slice(name.as_bytes());
  let s = core::str::from_utf8(&buf[..len]).ok()?;
  PathStr::from_str(s)
}

fn close_fd(fd: u64) {
  fs::close(fd);
}

fn copy_bytes_in(src: u64, src_off: u64, len: u64, dst: u64) -> Result<(), &'static str> {
  let buf = unsafe { &mut *core::ptr::addr_of_mut!(READ_BUF) };
  let mut left = len;
  let mut off = src_off;
  while left > 0 {
    let want = core::cmp::min(buf.len() as u64, left) as usize;
    read_exact_at(src, off, &mut buf[..want])?;
    if !fs::write_all(dst, &buf[..want]) {
      return Err("写入目标文件失败");
    }
    off += want as u64;
    left -= want as u64;
  }
  Ok(())
}

struct Lz4Reader {
  fd: u64,
  pos: u64,
  end: u64,
  buf: [u8; 512],
  bpos: usize,
  blen: usize,
}

impl Lz4Reader {
  fn new(fd: u64, pos: u64, len: u64) -> Self {
    Lz4Reader { fd, pos, end: pos + len, buf: [0; 512], bpos: 0, blen: 0 }
  }

  fn byte(&mut self) -> Option<u8> {
    if self.bpos >= self.blen {
      if self.pos >= self.end {
        return None;
      }
      let want = core::cmp::min(self.buf.len() as u64, self.end - self.pos) as usize;
      let n = fs::pread(self.fd, &mut self.buf[..want], self.pos as i64);
      if n <= 0 {
        return None;
      }
      self.bpos = 0;
      self.blen = n as usize;
      self.pos += n as u64;
    }
    let b = self.buf[self.bpos];
    self.bpos += 1;
    Some(b)
  }

  fn remaining(&self) -> u64 {
    (self.end - self.pos) + (self.blen - self.bpos) as u64
  }
}

struct Lz4Out<'a> {
  fd: u64,
  buf: [u8; 1024],
  len: usize,
  produced: u64,
  hist: &'a mut [u8; 65536],
  head: usize,
}

impl<'a> Lz4Out<'a> {
  fn new(fd: u64, hist: &'a mut [u8; 65536]) -> Self {
    Lz4Out { fd, buf: [0; 1024], len: 0, produced: 0, hist, head: 0 }
  }

  fn flush(&mut self) -> bool {
    if self.len == 0 {
      return true;
    }
    let ok = fs::write_all(self.fd, &self.buf[..self.len]);
    self.len = 0;
    ok
  }

  fn push(&mut self, b: u8) -> bool {
    self.hist[self.head] = b;
    self.head = (self.head + 1) % 65536;
    self.buf[self.len] = b;
    self.len += 1;
    self.produced += 1;
    if self.len == self.buf.len() {
      return self.flush();
    }
    true
  }

  fn at(&self, offset: usize) -> u8 {
    let idx = (self.head + 65536 - offset) % 65536;
    self.hist[idx]
  }
}

fn lz4_decompress_fd(
  fd: u64,
  src_off: u64,
  src_len: u64,
  dst: u64,
  expected: u64,
) -> Result<(), &'static str> {
  if expected == 0 {
    return if src_len == 0 { Ok(()) } else { Err("LZ4 空输出却包含数据") };
  }
  let mut r = Lz4Reader::new(fd, src_off, src_len);
  let hist = unsafe { &mut *core::ptr::addr_of_mut!(HIST_BUF) };
  let mut o = Lz4Out::new(dst, hist);
  while o.produced < expected {
    let tok = r.byte().ok_or("LZ4 数据提前结束")?;
    let mut lit = (tok >> 4) as u64;
    if lit == 15 {
      loop {
        let b = r.byte().ok_or("LZ4 字面量长度不完整")?;
        lit = lit.checked_add(b as u64).ok_or("LZ4 长度溢出")?;
        if b != 255 {
          break;
        }
      }
    }
    for _ in 0..lit {
      if o.produced >= expected {
        return Err("LZ4 字面量超出原始大小");
      }
      let b = r.byte().ok_or("LZ4 字面量数据不完整")?;
      if !o.push(b) {
        return Err("写入解压数据失败");
      }
    }
    if o.produced >= expected {
      break;
    }
    let lo = r.byte().ok_or("LZ4 匹配偏移不完整")?;
    let hi = r.byte().ok_or("LZ4 匹配偏移不完整")?;
    let offset = lo as usize | ((hi as usize) << 8);
    if offset == 0 || offset as u64 > o.produced {
      return Err("LZ4 匹配偏移无效");
    }
    let mut mlen = (tok & 0x0f) as u64 + 4;
    if (tok & 0x0f) == 15 {
      loop {
        let b = r.byte().ok_or("LZ4 匹配长度不完整")?;
        mlen = mlen.checked_add(b as u64).ok_or("LZ4 长度溢出")?;
        if b != 255 {
          break;
        }
      }
    }
    for _ in 0..mlen {
      if o.produced >= expected {
        return Err("LZ4 匹配超出原始大小");
      }
      let b = o.at(offset);
      if !o.push(b) {
        return Err("写入解压数据失败");
      }
    }
  }
  if !o.flush() {
    return Err("写入解压数据失败");
  }
  if r.remaining() != 0 {
    return Err("LZ4 数据尾部有多余字节");
  }
  Ok(())
}

fn extract_nup_file(fd: u64, p: &NupPath, dst: u64) -> Result<(), &'static str> {
  match p.compress {
    0 => {
      if p.file_size != p.original_size {
        return Err("未压缩文件大小字段不一致");
      }
      copy_bytes_in(fd, p.file_offset as u64, p.file_size as u64, dst)
    }
    1 => lz4_decompress_fd(
      fd,
      p.file_offset as u64,
      p.file_size as u64,
      dst,
      p.original_size as u64,
    ),
    _ => Err("不支持的 NUP 文件压缩类型"),
  }
}

fn write_all_str(fd: u64, s: &str) -> bool {
  fs::write_all(fd, s.as_bytes())
}

fn write_dec(fd: u64, mut v: u64) -> bool {
  let mut tmp = [0u8; 20];
  let mut n = 0usize;
  if v == 0 {
    return fs::write_all(fd, b"0");
  }
  while v > 0 {
    tmp[n] = b'0' + (v % 10) as u8;
    n += 1;
    v /= 10;
  }
  while n > 0 {
    n -= 1;
    if !fs::write_all(fd, &tmp[n..n + 1]) {
      return false;
    }
  }
  true
}

fn write_nupdb(rec: &PackageRec, paths: &[NupPath]) -> Result<(), &'static str> {
  if !ensure_dir(PKGS_DIR) {
    return Err("无法创建软件包数据库目录");
  }
  let name = rec.name.as_str();
  if name.contains('/') || name.is_empty() {
    return Err("软件包名称非法");
  }
  let dbp = db_path(name).ok_or("安装记录路径过长")?;
  let dbpath = dbp.as_str();
  let fd = fs::openat(
    fs::AT_FDCWD,
    dbpath,
    fs::O_WRONLY | fs::O_CREAT | fs::O_TRUNC,
  )
  .map_err(|_| "无法写入安装记录")?;
  let mut ok = true;
  ok &= write_all_str(fd, "[Installed]\nName=");
  ok &= write_all_str(fd, name);
  ok &= write_all_str(fd, "\nVersion=");
  ok &= write_all_str(fd, rec.version.as_str());
  ok &= write_all_str(fd, "\nInstallDate=");
  if let Some(t) = sys::localtime() {
    ok &= write_dec(fd, t.year as u64);
    ok &= fs::write_all(fd, b"-");
    if t.month < 10 {
      ok &= fs::write_all(fd, b"0");
    }
    ok &= write_dec(fd, t.month as u64);
    ok &= fs::write_all(fd, b"-");
    if t.day < 10 {
      ok &= fs::write_all(fd, b"0");
    }
    ok &= write_dec(fd, t.day as u64);
  } else {
    ok &= write_all_str(fd, "1970-01-01");
  }
  ok &= write_all_str(fd, "\nInstalledBy=root\n\n[Files]\n");
  for (i, p) in paths.iter().enumerate() {
    ok &= write_all_str(fd, "File");
    ok &= write_dec(fd, (i + 1) as u64);
    ok &= fs::write_all(fd, b"=");
    ok &= write_all_str(fd, p.as_str());
    ok &= fs::write_all(fd, b"\n");
  }
  let closed = fs::close(fd);
  if !ok || !closed {
    fs::unlink(dbpath);
    return Err("写入安装记录失败");
  }
  Ok(())
}

fn install_nup_path(
  path: &str,
  expect_name: Option<&str>,
  expect_ver: Option<&Version>,
  out: &mut dyn Sink,
) -> Result<usize, &'static str> {
  let fd = fs::openat(fs::AT_FDCWD, path, fs::O_RDONLY).map_err(|_| "无法打开安装包")?;
  let res = (|| -> Result<usize, &'static str> {
    let st = fs::fstat(fd).map_err(|_| "无法读取安装包状态")?;
    if st.mode != fs::MODE_FILE || st.size < 64 {
      return Err("安装包文件无效");
    }
    let (h, rec) = inspect_nup_fd(fd, st.size)?;
    if let Some(n) = expect_name {
      if rec.name.as_str() != n {
        return Err("安装包名称与计划不一致");
      }
    }
    if let Some(v) = expect_ver {
      if rec.version != *v {
        return Err("安装包版本与计划不一致");
      }
    }
    verify_signature(fd, &h)?;
    parse_nup_paths(fd, st.size, &h)?;
    if !ensure_dir(PKGS_DIR) {
      return Err("无法创建软件包数据库目录");
    }
    let count = h.file_count as usize;
    for i in 0..count {
      let p = unsafe { (*core::ptr::addr_of!(NUP_PATHS))[i] };
      let target = p.as_str();
      if !ensure_parent(target) {
        return Err("无法创建目标目录");
      }
      let dst = fs::openat(
        fs::AT_FDCWD,
        target,
        fs::O_WRONLY | fs::O_CREAT | fs::O_TRUNC,
      )
      .map_err(|_| "无法创建目标文件")?;
      let r = extract_nup_file(fd, &p, dst);
      let closed = fs::close(dst);
      if r.is_err() || !closed {
        fs::unlink(target);
        return Err(r.err().unwrap_or("写入目标文件失败"));
      }
      puts(out, "  写入 ");
      puts(out, target);
      putc(out, b'\n');
    }
    let paths = unsafe { &*core::ptr::addr_of!(NUP_PATHS) };
    write_nupdb(&rec, &paths[..count])?;
    let _ = h.total_uncompressed;
    Ok(count)
  })();
  close_fd(fd);
  res
}

fn parse_nupdb(text: &str) -> Option<DbInfo> {
  let mut db = DbInfo::new();
  let mut section = 0u8;
  for raw in text.lines() {
    let line = raw.trim();
    if line.is_empty() || line.starts_with('#') || line.starts_with(';') {
      continue;
    }
    if line.starts_with('[') && line.ends_with(']') {
      let sec = line[1..line.len() - 1].trim();
      section = if sec.eq_ignore_ascii_case("Installed") {
        1
      } else if sec.eq_ignore_ascii_case("Files") {
        2
      } else {
        0
      };
      continue;
    }
    let Some((k, v)) = line.split_once('=') else { continue };
    let k = k.trim();
    let v = v.trim();
    if section == 1 {
      if k.eq_ignore_ascii_case("Name") {
        db.name = Text::from_str(v)?;
      } else if k.eq_ignore_ascii_case("Version") {
        db.version = Version::parse(v)?;
      }
    } else if section == 2 && k.len() >= 4 && k.as_bytes()[..4].eq_ignore_ascii_case(b"file") {
      if (db.file_count as usize) < DB_FILES_MAX {
        db.files[db.file_count as usize] = PathStr::from_str(v)?;
        db.file_count += 1;
      }
    }
  }
  if db.name.is_empty() || db.version.as_str().is_empty() {
    return None;
  }
  Some(db)
}

#[derive(Clone, Copy)]
struct DbInfo {
  name: Text<MAX_NAME>,
  version: Version,
  files: [PathStr; DB_FILES_MAX],
  file_count: u8,
}

impl DbInfo {
  const fn new() -> Self {
    DbInfo {
      name: Text::new(),
      version: Version::zero(),
      files: [Text::new(); DB_FILES_MAX],
      file_count: 0,
    }
  }
}

fn read_db_file(path: &str) -> Option<DbInfo> {
  let fd = fs::openat(fs::AT_FDCWD, path, fs::O_RDONLY).ok()?;
  let st = fs::fstat(fd).ok()?;
  if st.mode != fs::MODE_FILE || st.size as usize >= DB_TEXT_MAX {
    fs::close(fd);
    return None;
  }
  let buf = unsafe { &mut *core::ptr::addr_of_mut!(DB_BUF) };
  let n = fs::read(fd, &mut buf[..st.size as usize]);
  fs::close(fd);
  if n < 0 {
    return None;
  }
  let text = core::str::from_utf8(&buf[..n as usize]).ok()?;
  parse_nupdb(text)
}

fn db_path(name: &str) -> Option<PathStr> {
  if name.is_empty() || name.contains('/') {
    return None;
  }
  let nb = name.as_bytes();
  let suffix = b".nupdb";
  let len = PKGS_DIR.len() + 1 + nb.len() + suffix.len();
  if len >= PATH_CAP {
    return None;
  }
  let mut buf = [0u8; PATH_CAP];
  let mut n = 0usize;
  buf[..PKGS_DIR.len()].copy_from_slice(PKGS_DIR.as_bytes());
  n += PKGS_DIR.len();
  buf[n] = b'/';
  n += 1;
  buf[n..n + nb.len()].copy_from_slice(nb);
  n += nb.len();
  buf[n..n + suffix.len()].copy_from_slice(suffix);
  n += suffix.len();
  let s = core::str::from_utf8(&buf[..n]).ok()?;
  PathStr::from_str(s)
}

fn open_db(name: &str) -> Option<DbInfo> {
  let p = db_path(name)?;
  read_db_file(p.as_str())
}

fn load_installed() -> usize {
  let installed = unsafe { &mut *core::ptr::addr_of_mut!(INSTALLED) };
  let mut n = 0usize;
  let Some(fd) = fs::opendir(PKGS_DIR) else {
    return 0;
  };
  loop {
    match fs::readdir(fd) {
      Some(Some(e)) => {
        let name = e.name();
        if !name.ends_with(".nupdb") {
          continue;
        }
        let p = join_path(PKGS_DIR, name);
        let Some(p) = p else { continue };
        if let Some(db) = read_db_file(p.as_str()) {
          let mut dup = false;
          for i in 0..n {
            if installed[i].name == db.name {
              dup = true;
              break;
            }
          }
          if !dup && n < installed.len() {
            installed[n] = InstalledPkg { name: db.name, version: db.version };
            n += 1;
          }
        }
      }
      Some(None) => break,
      None => break,
    }
  }
  fs::close(fd);
  n
}

struct Sources {
  dirs: [Text<SRC_LEN>; MAX_SRC],
  len: usize,
  unsupported_remote: bool,
}

impl Sources {
  fn new() -> Self {
    Sources { dirs: [Text::new(); MAX_SRC], len: 0, unsupported_remote: false }
  }

  fn add(&mut self, dir: &str) {
    if self.len >= MAX_SRC || dir.is_empty() {
      return;
    }
    let mut d = dir.trim();
    if let Some(rest) = d.strip_prefix("file://") {
      d = rest;
    }
    if d.starts_with("http://") || d.starts_with("https://") {
      self.unsupported_remote = true;
      return;
    }
    if let Some(t) = Text::<SRC_LEN>::from_str(d) {
      for i in 0..self.len {
        if self.dirs[i] == t {
          return;
        }
      }
      self.dirs[self.len] = t;
      self.len += 1;
    }
  }

  fn dirs(&self) -> &[Text<SRC_LEN>] {
    &self.dirs[..self.len]
  }
}

fn load_sources(
  shell: &mut super::Shell,
  override_repo: Option<&str>,
  out: &mut Sources,
  sink: &mut dyn Sink,
) -> bool {
  *out = Sources::new();
  if let Some(r) = override_repo {
    out.add(r);
    if out.len == 0 {
      err_line(sink, "无效的仓库目录");
      return false;
    }
    return true;
  }
  let mut buf = [0u8; 4096];
  let n = shell.read_file(REPO_CONF.as_bytes(), &mut buf);
  if n == 0 {
    out.add(DEFAULT_REPO);
    return true;
  }
  if let Ok(text) = core::str::from_utf8(&buf[..n]) {
    for raw in text.lines() {
      let line = raw.trim();
      if line.is_empty() || line.starts_with('#') || line.starts_with(';') {
        continue;
      }
      if let Some((k, v)) = line.split_once('=') {
        let k = k.trim();
        if k.eq_ignore_ascii_case("Repo") || k.eq_ignore_ascii_case("Source") {
          out.add(v.trim());
        }
      } else {
        out.add(line);
      }
    }
  }
  if out.len == 0 && !out.unsupported_remote {
    out.add(DEFAULT_REPO);
  }
  true
}

fn scan_repo_dir(dir: &str, out: &mut dyn Sink) -> usize {
  let cat = unsafe { &mut *core::ptr::addr_of_mut!(CAT) };
  let Some(fd) = fs::opendir(dir) else {
    return 0;
  };
  let mut added = 0usize;
  loop {
    match fs::readdir(fd) {
      Some(Some(e)) => {
        let name = e.name();
        if !name.ends_with(".nup") || name.len() >= pkgdep::MAX_FILE {
          continue;
        }
        let Some(p) = join_path(dir, name) else { continue };
        let Ok(pfd) = fs::openat(fs::AT_FDCWD, p.as_str(), fs::O_RDONLY) else {
          continue;
        };
        let st = fs::fstat(pfd).ok();
        let inspection = st.and_then(|s| {
          if s.mode == fs::MODE_FILE && s.size >= 64 {
            inspect_nup_fd(pfd, s.size).ok()
          } else {
            None
          }
        });
        fs::close(pfd);
        let Some((_h, mut rec)) = inspection else { continue };
        if rec.name.is_empty() || rec.version.as_str().is_empty() {
          continue;
        }
        let Some(fname) = Text::<{ pkgdep::MAX_FILE }>::from_str(name) else { continue };
        rec.filename = fname;
        if cat.find_exact(rec.name.as_str(), &rec.version).is_some() {
          continue;
        }
        if cat.push(rec) {
          added += 1;
        } else {
          let _ = out;
          break;
        }
      }
      Some(None) => break,
      None => break,
    }
  }
  fs::close(fd);
  added
}

fn load_catalog(sources: &Sources, out: &mut dyn Sink) -> usize {
  let cat = unsafe { &mut *core::ptr::addr_of_mut!(CAT) };
  cat.clear();
  let mut n = 0usize;
  for d in sources.dirs() {
    n += scan_repo_dir(d.as_str(), out);
  }
  // Cached archives stay discoverable even if the repo directory was removed.
  n += scan_repo_dir(CACHE_DIR, out);
  n
}

fn find_source_file(filename: &str, sources: &Sources) -> Option<PathStr> {
  for d in sources.dirs() {
    let Some(p) = join_path(d.as_str(), filename) else { continue };
    if let Some(st) = fs::stat(p.as_str()) {
      if st.mode == fs::MODE_FILE {
        return Some(p);
      }
    }
  }
  None
}

fn copy_file(src: &str, dst: &str) -> Result<(), &'static str> {
  let infd = fs::openat(fs::AT_FDCWD, src, fs::O_RDONLY).map_err(|_| "无法打开仓库文件")?;
  let st = fs::fstat(infd).map_err(|_| "无法读取仓库文件状态")?;
  let outfd = fs::openat(
    fs::AT_FDCWD,
    dst,
    fs::O_WRONLY | fs::O_CREAT | fs::O_TRUNC,
  )
  .map_err(|_| "无法写入缓存文件")?;
  let res = copy_bytes_in(infd, 0, st.size, outfd);
  let c1 = fs::close(infd);
  let c2 = fs::close(outfd);
  if res.is_err() || !c1 || !c2 {
    fs::unlink(dst);
    return Err(res.err().unwrap_or("复制缓存失败"));
  }
  Ok(())
}

fn print_conflict(rep: &ConflictReport, sources: &Sources, out: &mut dyn Sink) {
  puts(out, "novus-pkg: 依赖解析失败（");
  puts(out, rep.kind.label());
  puts(out, "）：");
  puts(out, rep.subject.as_str());
  putc(out, b'\n');
  match rep.kind {
    ConflictKind::MissingPackage => {
      puts(out, "  仓库中没有找到该软件包，请检查包名或添加包含它的仓库源。\n");
    }
    ConflictKind::DependencyCycle => {
      puts(out, "  依赖关系形成环路：");
      for i in 0..rep.cycle_len as usize {
        if i > 0 {
          puts(out, " -> ");
        }
        puts(out, rep.cycle[i].as_str());
      }
      putc(out, b'\n');
    }
    ConflictKind::TooComplex => {
      puts(out, "  依赖图超过解析器上限，请减少一次安装的软件包数量。\n");
    }
    ConflictKind::NoMatchingVersion => {
      puts(out, "  依赖约束：\n");
      for i in 0..rep.req_len as usize {
        let r = rep.reqs[i];
        puts(out, "    - ");
        puts(out, r.requester.as_str());
        puts(out, " 要求 ");
        puts(out, rep.subject.as_str());
        putc(out, b' ');
        put_cons(out, &r.cons);
        putc(out, b'\n');
      }
      if let Some(iv) = rep.installed {
        puts(out, "  已安装版本：");
        puts(out, iv.as_str());
        putc(out, b'\n');
      }
      puts(out, "  仓库可用版本：");
      if rep.avail_len == 0 {
        puts(out, "（无）");
      } else {
        for i in 0..rep.avail_len as usize {
          if i > 0 {
            puts(out, ", ");
          }
          puts(out, rep.available[i].as_str());
        }
      }
      putc(out, b'\n');
    }
  }
  let cat = unsafe { &*core::ptr::addr_of!(CAT) };
  let sug = rep.suggestions(cat);
  puts(out, "处理方案：\n");
  let mut opt = 0usize;
  for s in sug.items() {
    opt += 1;
    puts(out, "  ");
    put_dec(out, opt as u64);
    puts(out, ". ");
    match s.kind {
      SuggestionKind::RemoveInstalled => {
        puts(out, "移除已安装的冲突版本 ");
        puts(out, s.pkg.as_str());
        puts(out, "：novus-remove ");
        puts(out, s.pkg.as_str());
        putc(out, b'\n');
      }
      SuggestionKind::DropRoot => {
        puts(out, "单独安装 ");
        puts(out, s.pkg.as_str());
        puts(out, "（不一起安装 ");
        puts(out, s.other.as_str());
        puts(out, "）：novus-pkg install ");
        puts(out, s.pkg.as_str());
        puts(out, " --drop ");
        puts(out, s.other.as_str());
        putc(out, b'\n');
      }
      SuggestionKind::ChangeRequester => {
        puts(out, "把依赖方 ");
        puts(out, s.pkg.as_str());
        puts(out, " 切换到兼容版本 ");
        puts(out, s.version.as_str());
        puts(out, "：novus-pkg install ");
        puts(out, s.pkg.as_str());
        putc(out, b'@');
        puts(out, s.version.as_str());
        putc(out, b'\n');
      }
    }
  }
  if opt == 0 {
    puts(out, "  1. 检查仓库中依赖方或被依赖包的可用版本，升级/替换其中一个后重试。\n");
  }
  if rep.kind == ConflictKind::NoMatchingVersion {
    puts(out, "  也可用 `novus-pkg install <包>@<版本>` 或 `--pin 包=版本` 明确指定候选版本，或用 `--drop <包>` 排除冲突的根请求。\n");
  }
  let _ = sources;
}

fn print_plan(plan: &Plan, dry_run: bool, out: &mut dyn Sink) {
  if plan.len == 0 {
    puts(out, if dry_run { "依赖解析结果：无需变更" } else { "所有依赖已满足，无需安装。" });
    puts(out, "（已安装且满足 ");
    put_dec(out, plan.kept_installed as u64);
    puts(out, " 个包）\n");
    return;
  }
  puts(out, if dry_run { "依赖解析结果（dry-run）：\n" } else { "依赖解析成功，安装顺序（依赖优先）：\n" });
  let cat = unsafe { &*core::ptr::addr_of!(CAT) };
  for (i, item) in plan.items().iter().enumerate() {
    puts(out, "  ");
    put_dec(out, (i + 1) as u64);
    puts(out, ". ");
    if item.is_upgrade() {
      puts(out, "[升级] ");
    } else {
      puts(out, "[安装] ");
    }
    puts(out, item.name.as_str());
    putc(out, b' ');
    puts(out, item.version.as_str());
    if let Some(prev) = item.previous {
      puts(out, "（当前 ");
      puts(out, prev.as_str());
      puts(out, "）");
    }
    if let Some(rec) = cat.recs.get(item.rec_index) {
      if !rec.filename.is_empty() {
        puts(out, " ");
        puts(out, rec.filename.as_str());
      }
    }
    putc(out, b'\n');
  }
}

fn apply_plan(
  plan: &Plan,
  local: Option<(&str, &str, &Version)>,
  sources: &Sources,
  out: &mut dyn Sink,
) -> bool {
  let cat = unsafe { &*core::ptr::addr_of!(CAT) };
  for item in plan.items() {
    let local_match = local
      .map(|(_, n, v)| n == item.name.as_str() && v == &item.version)
      .unwrap_or(false);
    let archive: PathStr;
    if local_match {
      let (path, _, _) = local.unwrap();
      match PathStr::from_str(path) {
        Some(p) => archive = p,
        None => {
          err_line(out, "本地安装包路径过长");
          return false;
        }
      }
      puts(out, "安装本地包 ");
      puts(out, item.name.as_str());
      putc(out, b' ');
      puts(out, item.version.as_str());
      putc(out, b'\n');
    } else {
      let Some(rec) = cat.recs.get(item.rec_index) else {
        err_line(out, "仓库包记录索引无效");
        return false;
      };
      let fname = rec.filename.as_str();
      if fname.is_empty() {
        err_line(out, "仓库条目缺少 File 文件名");
        return false;
      }
      if !ensure_dir(CACHE_DIR) {
        err_line(out, "无法创建缓存目录");
        return false;
      }
      let Some(cache_path) = join_path(CACHE_DIR, fname) else {
        err_line(out, "缓存路径过长");
        return false;
      };
      let cached = fs::stat(cache_path.as_str())
        .map(|s| s.mode == fs::MODE_FILE)
        .unwrap_or(false);
      if cached {
        archive = cache_path;
      } else {
        let Some(src_path) = find_source_file(fname, sources) else {
          puts(out, "novus-pkg: 仓库源中缺少安装包 ");
          puts(out, fname);
          putc(out, b'\n');
          return false;
        };
        if let Err(e) = copy_file(src_path.as_str(), cache_path.as_str()) {
          puts(out, "novus-pkg: 拉取 ");
          puts(out, fname);
          puts(out, " 失败：");
          puts(out, e);
          putc(out, b'\n');
          return false;
        }
        puts(out, "拉取 ");
        puts(out, fname);
        puts(out, " -> ");
        puts(out, cache_path.as_str());
        putc(out, b'\n');
        archive = cache_path;
      }
    }
    match install_nup_path(
      archive.as_str(),
      Some(item.name.as_str()),
      Some(&item.version),
      out,
    ) {
      Ok(files) => {
        puts(out, "已安装 ");
        puts(out, item.name.as_str());
        putc(out, b' ');
        puts(out, item.version.as_str());
        puts(out, "（");
        put_dec(out, files as u64);
        puts(out, " 个文件）\n");
      }
      Err(e) => {
        puts(out, "novus-pkg: 安装 ");
        puts(out, item.name.as_str());
        puts(out, " 失败：");
        puts(out, e);
        putc(out, b'\n');
        return false;
      }
    }
  }
  puts(out, "完成：安装/升级 ");
  put_dec(out, plan.len as u64);
  puts(out, " 个软件包。\n");
  true
}

fn solve_transaction(
  roots: &[Dependency],
  drops: &[Text<MAX_NAME>],
  pins: &[Pin],
  installed_count: usize,
  out: &mut dyn Sink,
) -> Option<Result<Plan, ConflictReport>> {
  let installed = unsafe { &*core::ptr::addr_of!(INSTALLED) };
  let cat = unsafe { &*core::ptr::addr_of!(CAT) };
  let mut filtered = [Dependency { name: Text::new(), cons: pkgdep::Constraint::any() }; MAX_LOCAL_ROOTS];
  let mut fn_len = 0usize;
  for r in roots {
    let mut drop = false;
    for d in drops {
      if *d == r.name {
        drop = true;
        break;
      }
    }
    if drop {
      continue;
    }
    if fn_len < MAX_LOCAL_ROOTS {
      filtered[fn_len] = *r;
      fn_len += 1;
    }
  }
  if fn_len == 0 {
    err_line(out, "没有可安装的软件包（全部被 --drop 排除或未指定）");
    return None;
  }
  let res = pkgdep::resolve(cat, &installed[..installed_count], &filtered[..fn_len], pins);
  Some(res)
}

fn parse_common_opts<'a>(
  cmd: &'a Cmd,
  start: usize,
  roots: &mut [Dependency; MAX_LOCAL_ROOTS],
  root_len: &mut usize,
  drops: &mut [Text<MAX_NAME>; 4],
  drop_len: &mut usize,
  pins: &mut [Pin; MAX_PINS],
  pin_len: &mut usize,
  dry_run: &mut bool,
  repo: &mut Option<&'a str>,
  out: &mut dyn Sink,
) -> Result<(), i32> {
  let mut i = start;
  while i < cmd.argc {
    let Some(arg) = arg_str(cmd, i) else {
      err_line(out, "参数不是有效 UTF-8");
      return Err(2);
    };
    match arg {
      "--help" | "-h" => return Err(-1),
      "--dry-run" | "-n" => *dry_run = true,
      "--repo" => {
        i += 1;
        let Some(v) = arg_str(cmd, i) else { return Err(2) };
        *repo = Some(v);
      }
      "--drop" => {
        i += 1;
        let Some(v) = arg_str(cmd, i) else { return Err(2) };
        let Some(name) = Text::<MAX_NAME>::from_str(v) else { return Err(2) };
        if *drop_len < drops.len() {
          drops[*drop_len] = name;
          *drop_len += 1;
        }
      }
      "--pin" => {
        i += 1;
        let Some(v) = arg_str(cmd, i) else { return Err(2) };
        let Some(eq) = v.find('=') else { return Err(2) };
        let name = &v[..eq];
        let ver = Version::parse(&v[eq + 1..]);
        let (Some(name), Some(ver)) = (Text::<MAX_NAME>::from_str(name), ver) else {
          return Err(2);
        };
        if *pin_len < pins.len() {
          pins[*pin_len] = Pin { name, version: ver };
          *pin_len += 1;
        }
      }
      _ if arg.starts_with('-') => {
        err_line(out, "未知选项");
        return Err(2);
      }
      _ => {
        let Some(dep) = pkgdep::parse_package_spec(arg) else {
          err_line(out, "软件包规格无效");
          return Err(2);
        };
        if *root_len < roots.len() {
          roots[*root_len] = dep;
          *root_len += 1;
        }
      }
    }
    i += 1;
  }
  Ok(())
}

fn cmd_install_or_resolve(
  shell: &mut super::Shell,
  cmd: &Cmd,
  out: &mut dyn Sink,
  dry_only: bool,
) -> i32 {
  let mut roots = [Dependency { name: Text::new(), cons: pkgdep::Constraint::any() }; MAX_LOCAL_ROOTS];
  let mut drop = [Text::new(); 4];
  let mut pins = [Pin { name: Text::new(), version: Version::zero() }; MAX_PINS];
  let mut root_len = 0usize;
  let mut drop_len = 0usize;
  let mut pin_len = 0usize;
  let mut dry = dry_only;
  let mut repo = None;
  match parse_common_opts(
    cmd,
    2,
    &mut roots,
    &mut root_len,
    &mut drop,
    &mut drop_len,
    &mut pins,
    &mut pin_len,
    &mut dry,
    &mut repo,
    out,
  ) {
    Ok(()) => {}
    Err(-1) => {
      super::cmds::help_print_topic(b"novus-pkg", out);
      return 0;
    }
    Err(_) => {
      super::cmds::help_print_topic(b"novus-pkg", out);
      return 2;
    }
  }
  if root_len == 0 {
    super::cmds::help_print_topic(b"novus-pkg", out);
    return 2;
  }
  let mut sources = Sources::new();
  if !load_sources(shell, repo, &mut sources, out) {
    return 2;
  }
  let installed_count = load_installed();
  load_catalog(&sources, out);
  let Some(res) = solve_transaction(&roots[..root_len], &drop[..drop_len], &pins[..pin_len], installed_count, out) else {
    return 1;
  };
  match res {
    Ok(plan) => {
      if dry || dry_only {
        print_plan(&plan, true, out);
        return 0;
      }
      print_plan(&plan, false, out);
      if plan.len == 0 {
        return 0;
      }
      if apply_plan(&plan, None, &sources, out) { 0 } else { 1 }
    }
    Err(rep) => {
      print_conflict(&rep, &sources, out);
      1
    }
  }
}

pub(super) fn cmd_novus_install(shell: &mut super::Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
  if cmd.argc == 2 && (cmd.argv[1] == b"--help" || cmd.argv[1] == b"-h") {
    super::cmds::help_print_topic(b"novus-install", out);
    return 0;
  }
  let mut dry = false;
  let mut repo: Option<&str> = None;
  let mut pins = [Pin { name: Text::new(), version: Version::zero() }; MAX_PINS];
  let mut pin_len = 0usize;
  let mut file_arg: Option<&str> = None;
  let mut i = 1usize;
  while i < cmd.argc {
    let Some(arg) = arg_str(cmd, i) else { return 2 };
    match arg {
      "--help" | "-h" => {
        super::cmds::help_print_topic(b"novus-install", out);
        return 0;
      }
      "--dry-run" | "-n" => dry = true,
      "--repo" => {
        i += 1;
        let Some(v) = arg_str(cmd, i) else { return 2 };
        repo = Some(v);
      }
      "--pin" => {
        i += 1;
        let Some(v) = arg_str(cmd, i) else { return 2 };
        let Some(eq) = v.find('=') else { return 2 };
        let (Some(name), Some(ver)) = (
          Text::<MAX_NAME>::from_str(&v[..eq]),
          Version::parse(&v[eq + 1..]),
        ) else {
          return 2;
        };
        if pin_len < pins.len() {
          pins[pin_len] = Pin { name, version: ver };
          pin_len += 1;
        }
      }
      _ if arg.starts_with('-') => {
        err_line(out, "未知选项");
        return 2;
      }
      _ => file_arg = Some(arg),
    }
    i += 1;
  }
  let Some(file) = file_arg else {
    super::cmds::help_print_topic(b"novus-install", out);
    return 2;
  };
  if !file.ends_with(".nup") {
    err_line(out, "请提供 .nup 安装包");
    return 2;
  }
  let mut absbuf = [0u8; PATH_CAP];
  let n = shell.abs_path(file.as_bytes(), &mut absbuf);
  if n == 0 || n >= PATH_CAP || !absbuf[..n].ends_with(file.as_bytes()) {
    err_line(out, "安装包路径无效或过长");
    return 2;
  }
  let abs = match core::str::from_utf8(&absbuf[..n]) {
    Ok(s) => s,
    Err(_) => return 2,
  };
  let Ok(fd) = fs::openat(fs::AT_FDCWD, abs, fs::O_RDONLY) else {
    err_line(out, "无法打开安装包");
    return 1;
  };
  let st = fs::fstat(fd).ok();
  let inspect = st.and_then(|s| {
    if s.mode == fs::MODE_FILE && s.size >= 64 {
      inspect_nup_fd(fd, s.size).ok()
    } else {
      None
    }
  });
  fs::close(fd);
  let Some((_h, mut rec)) = inspect else {
    err_line(out, "安装包格式无效或清单损坏");
    return 1;
  };

  let mut sources = Sources::new();
  if !load_sources(shell, repo, &mut sources, out) {
    return 2;
  }
  let installed_count = load_installed();
  load_catalog(&sources, out);
  // Ensure the local package's own manifest is in the catalog even when the
  // repository does not carry it.
  {
    let cat = unsafe { &mut *core::ptr::addr_of_mut!(CAT) };
    if cat.find_exact(rec.name.as_str(), &rec.version).is_none() {
      rec.filename = Text::new();
      if !cat.push(rec) {
        err_line(out, "软件包目录已满");
        return 1;
      }
    }
  }
  // Keep a copy of the package's metadata for comparison (not clobbered by
  // scan/load operations that write MANIFEST_BUF).
  let root = Dependency {
    name: rec.name,
    cons: pkgdep::Constraint {
      op: pkgdep::CondOp::Eq,
      ver: rec.version,
    },
  };
  let Some(res) = solve_transaction(&[root], &[], &pins[..pin_len], installed_count, out) else {
    return 1;
  };
  match res {
    Ok(plan) => {
      if dry {
        print_plan(&plan, true, out);
        return 0;
      }
      print_plan(&plan, false, out);
      if plan.len == 0 {
        return 0;
      }
      if apply_plan(&plan, Some((abs, rec.name.as_str(), &rec.version)), &sources, out) {
        0
      } else {
        1
      }
    }
    Err(rep) => {
      print_conflict(&rep, &sources, out);
      1
    }
  }
}

fn remove_one(name: &str, force: bool, installed_count: usize, out: &mut dyn Sink) -> bool {
  let cat = unsafe { &*core::ptr::addr_of!(CAT) };
  let installed = unsafe { &*core::ptr::addr_of!(INSTALLED) };
  if !force {
    for i in 0..installed_count {
      let p = installed[i];
      if p.name.as_str() == name {
        continue;
      }
      if let Some(idx) = cat.find_exact(p.name.as_str(), &p.version) {
        for d in cat.recs[idx].deps() {
          if d.name.as_str() == name {
            puts(out, "novus-remove: 无法移除 ");
            puts(out, name);
            puts(out, "：已安装的 ");
            puts(out, p.name.as_str());
            puts(out, " 依赖它（可用 --force 强制移除）\n");
            return false;
          }
        }
      }
    }
  }
  let Some(db) = open_db(name) else {
    puts(out, "novus-remove: 未安装 ");
    puts(out, name);
    putc(out, b'\n');
    return false;
  };
  let mut deleted = 0usize;
  for i in 0..db.file_count as usize {
    let f = db.files[i];
    if fs::stat(f.as_str()).is_some() {
      if fs::unlink(f.as_str()) {
        deleted += 1;
      } else {
        puts(out, "novus-remove: 警告：无法删除 ");
        puts(out, f.as_str());
        putc(out, b'\n');
      }
    }
  }
  let Some(rec_path) = db_path(name) else { return false };
  if !fs::unlink(rec_path.as_str()) {
    puts(out, "novus-remove: 无法删除安装记录 ");
    puts(out, rec_path.as_str());
    putc(out, b'\n');
    return false;
  }
  puts(out, "已移除 ");
  puts(out, db.name.as_str());
  putc(out, b' ');
  puts(out, db.version.as_str());
  puts(out, "（删除 ");
  put_dec(out, deleted as u64);
  puts(out, " 个文件）\n");
  true
}

fn cmd_remove_common(shell: &mut super::Shell, cmd: &Cmd, out: &mut dyn Sink, start: usize) -> i32 {
  if cmd.argc == start + 1 && (cmd.argv[start] == b"--help" || cmd.argv[start] == b"-h") {
    super::cmds::help_print_topic(b"novus-remove", out);
    return 0;
  }
  let mut force = false;
  let mut names = [Text::<MAX_NAME>::new(); 8];
  let mut n = 0usize;
  let mut i = start;
  while i < cmd.argc {
    let Some(arg) = arg_str(cmd, i) else { return 2 };
    match arg {
      "--help" | "-h" => {
        super::cmds::help_print_topic(b"novus-remove", out);
        return 0;
      }
      "--force" | "-f" => force = true,
      _ if arg.starts_with('-') => {
        err_line(out, "未知选项");
        return 2;
      }
      _ => {
        let Some(t) = Text::<MAX_NAME>::from_str(arg) else { return 2 };
        if n < names.len() {
          names[n] = t;
          n += 1;
        }
      }
    }
    i += 1;
  }
  if n == 0 {
    super::cmds::help_print_topic(b"novus-remove", out);
    return 2;
  }
  let installed_count = load_installed();
  let mut sources = Sources::new();
  let _ = load_sources(shell, None, &mut sources, out);
  load_catalog(&sources, out);
  for j in 0..n {
    if !remove_one(names[j].as_str(), force, installed_count, out) {
      return 1;
    }
  }
  0
}

pub(super) fn cmd_novus_remove(shell: &mut super::Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
  cmd_remove_common(shell, cmd, out, 1)
}

fn cmd_list(_shell: &mut super::Shell, out: &mut dyn Sink) -> i32 {
  let Some(fd) = fs::opendir(PKGS_DIR) else {
    return 0;
  };
  loop {
    match fs::readdir(fd) {
      Some(Some(e)) => {
        let name = e.name();
        if !name.ends_with(".nupdb") {
          continue;
        }
        let Some(p) = join_path(PKGS_DIR, name) else { continue };
        if let Some(db) = read_db_file(p.as_str()) {
          puts(out, db.name.as_str());
          putc(out, b' ');
          puts(out, db.version.as_str());
          putc(out, b'\n');
        }
      }
      Some(None) => break,
      None => break,
    }
  }
  fs::close(fd);
  0
}

fn cmd_info(name: &str, out: &mut dyn Sink) -> i32 {
  let db = open_db(name);
  let cat = unsafe { &*core::ptr::addr_of!(CAT) };
  let top = cat.find_highest(name);
  if db.is_none() && top.is_none() {
    puts(out, "novus-pkg: 未找到软件包 ");
    puts(out, name);
    putc(out, b'\n');
    return 1;
  }
  puts(out, "Name: ");
  puts(out, name);
  putc(out, b'\n');
  if let Some(db) = db {
    puts(out, "Installed: ");
    puts(out, db.version.as_str());
    puts(out, " (");
    put_dec(out, db.file_count as u64);
    puts(out, " files)\n");
  }
  if let Some(idx) = top {
    let rec = &cat.recs[idx];
    puts(out, "Available: ");
    puts(out, rec.version.as_str());
    putc(out, b' ');
    puts(out, rec.arch.as_str());
    puts(out, " release ");
    put_dec(out, rec.release as u64);
    putc(out, b'\n');
    if !rec.filename.is_empty() {
      puts(out, "File: ");
      puts(out, rec.filename.as_str());
      putc(out, b'\n');
    }
    if !rec.summary.is_empty() {
      puts(out, "Summary: ");
      puts(out, rec.summary.as_str());
      putc(out, b'\n');
    }
    puts(out, "Dependencies:");
    if rec.dep_count == 0 {
      puts(out, " (none)");
      putc(out, b'\n');
    } else {
      putc(out, b'\n');
      for d in rec.deps() {
        puts(out, "  ");
        puts(out, d.name.as_str());
        putc(out, b' ');
        put_cons(out, &d.cons);
        putc(out, b'\n');
      }
    }
  }
  0
}

fn cmd_search(term: Option<&str>, out: &mut dyn Sink) -> i32 {
  let cat = unsafe { &*core::ptr::addr_of!(CAT) };
  for i in 0..cat.len {
    let rec = &cat.recs[i];
    let hit = term.map_or(true, |t| {
      rec.name.as_str().contains(t) || rec.summary.as_str().contains(t)
    });
    if !hit {
      continue;
    }
    puts(out, rec.name.as_str());
    putc(out, b' ');
    puts(out, rec.version.as_str());
    puts(out, " r");
    put_dec(out, rec.release as u64);
    if !rec.summary.is_empty() {
      puts(out, " - ");
      puts(out, rec.summary.as_str());
    }
    putc(out, b'\n');
  }
  0
}

fn cmd_check(shell: &mut super::Shell, out: &mut dyn Sink) -> i32 {
  let mut sources = Sources::new();
  if !load_sources(shell, None, &mut sources, out) {
    return 2;
  }
  let installed_count = load_installed();
  load_catalog(&sources, out);
  let installed = unsafe { &*core::ptr::addr_of!(INSTALLED) };
  let cat = unsafe { &*core::ptr::addr_of!(CAT) };
  let roots: [Dependency; 0] = [];
  let pins: [Pin; 0] = [];
  match pkgdep::resolve(cat, &installed[..installed_count], &roots, &pins) {
    Ok(plan) => {
      if plan.len == 0 {
        puts(out, "依赖检查通过：");
        put_dec(out, installed_count as u64);
        puts(out, " 个已安装软件包依赖均满足。\n");
        0
      } else {
        puts(out, "依赖检查发现未满足或可更新的依赖：\n");
        print_plan(&plan, true, out);
        1
      }
    }
    Err(rep) => {
      print_conflict(&rep, &sources, out);
      1
    }
  }
}

pub(super) fn cmd_novus_pkg(shell: &mut super::Shell, cmd: &Cmd, _stdin: &mut Stdin, out: &mut dyn Sink) -> i32 {
  if cmd.argc < 2 {
    super::cmds::help_print_topic(b"novus-pkg", out);
    return 2;
  }
  let Some(sub) = arg_str(cmd, 1) else { return 2 };
  match sub {
    "--help" | "-h" => {
      super::cmds::help_print_topic(b"novus-pkg", out);
      0
    }
    "install" => cmd_install_or_resolve(shell, cmd, out, false),
    "resolve" => cmd_install_or_resolve(shell, cmd, out, true),
    "list" => {
      let mut sources = Sources::new();
      let _ = load_sources(shell, None, &mut sources, out);
      cmd_list(shell, out)
    }
    "info" => {
      if cmd.argc != 3 {
        super::cmds::help_print_topic(b"novus-pkg", out);
        return 2;
      }
      let Some(name) = arg_str(cmd, 2) else { return 2 };
      let mut sources = Sources::new();
      let _ = load_sources(shell, None, &mut sources, out);
      load_catalog(&sources, out);
      cmd_info(name, out)
    }
    "search" => {
      let term = if cmd.argc >= 3 { arg_str(cmd, 2) } else { None };
      let mut sources = Sources::new();
      let _ = load_sources(shell, None, &mut sources, out);
      load_catalog(&sources, out);
      cmd_search(term, out)
    }
    "check" => {
      if cmd.argc != 2 {
        return 2;
      }
      cmd_check(shell, out)
    }
    "remove" | "uninstall" => cmd_remove_common(shell, cmd, out, 2),
    _ => {
      super::cmds::help_print_topic(b"novus-pkg", out);
      2
    }
  }
}
