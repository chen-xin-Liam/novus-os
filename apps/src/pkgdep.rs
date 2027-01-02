//! Software package dependency resolver for Novus OS.
//!
//! This module is pure logic (no syscalls, no allocator) so the shell package
//! manager and the host regression test run the exact same code. It parses
//! the text manifest described by the frozen NUP V1.0 specification plus a
//! repository index made of concatenated manifest blocks, compares semantic
//! versions, and solves dependency constraints with backtracking.
//!
//! On failure it returns a structured [`ConflictReport`] that names the
//! package, every competing requirement (who asked for which range), the
//! installed version (if any), available repository versions, and actionable
//! resolution suggestions (drop a root request, remove an installed package,
//! or switch a dependency provider to another version).

#![allow(dead_code)]

use core::cmp::Ordering;

pub const MAX_NAME: usize = 40;
pub const MAX_VERSION: usize = 24;
pub const MAX_ARCH: usize = 12;
pub const MAX_FILE: usize = 48;
pub const MAX_SUMMARY: usize = 80;
pub const MAX_DEPS: usize = 6;
pub const MAX_CATALOG: usize = 48;
pub const MAX_INSTALLED: usize = 32;
pub const MAX_PLAN: usize = 48;
pub const MAX_REQS: usize = 96;
pub const MAX_PINS: usize = 8;
pub const MAX_CONFLICT_REQS: usize = 8;
pub const MAX_AVAILABLE: usize = 16;
pub const MAX_CYCLE: usize = 12;
pub const MAX_ROOTS: usize = 4;
pub const MAX_SUGGESTIONS: usize = 4;

/// Fixed-capacity UTF-8 string used throughout this allocator-free module.
#[derive(Clone, Copy)]
pub struct Text<const N: usize> {
  buf: [u8; N],
  len: u8,
}

impl<const N: usize> Text<N> {
  pub const fn new() -> Self {
    Text { buf: [0; N], len: 0 }
  }

  pub fn from_str(s: &str) -> Option<Self> {
    let b = s.as_bytes();
    if b.len() > N || b.len() > u8::MAX as usize {
      return None;
    }
    let mut out = Text::new();
    out.buf[..b.len()].copy_from_slice(b);
    out.len = b.len() as u8;
    Some(out)
  }

  /// Truncate to `N` bytes only when the result stays on a UTF-8 boundary.
  pub fn truncated(s: &str) -> Self {
    if let Some(t) = Self::from_str(s) {
      return t;
    }
    let b = s.as_bytes();
    let mut end = N.min(b.len());
    while end > 0 && (b[end - 1] & 0xC0) == 0x80 {
      end -= 1;
    }
    let mut out = Text::new();
    out.buf[..end].copy_from_slice(&b[..end]);
    out.len = end as u8;
    out
  }

  pub fn as_str(&self) -> &str {
    core::str::from_utf8(&self.buf[..self.len as usize]).unwrap_or("")
  }

  pub fn len(&self) -> usize {
    self.len as usize
  }

  pub fn is_empty(&self) -> bool {
    self.len == 0
  }

  pub fn eq_ignore_ascii(&self, s: &str) -> bool {
    self.as_str().eq_ignore_ascii_case(s)
  }
}

impl<const N: usize> PartialEq for Text<N> {
  fn eq(&self, other: &Self) -> bool {
    self.as_str() == other.as_str()
  }
}
impl<const N: usize> Eq for Text<N> {}

/// Semantic-ish version: up to four numeric components, optional `-pre`
/// suffix. Build metadata after `+` is ignored for ordering, as in SemVer.
#[derive(Clone, Copy)]
pub struct Version {
  raw: Text<MAX_VERSION>,
  parts: [u32; 4],
  has_pre: bool,
  pre: Text<16>,
}

impl Version {
  pub const fn zero() -> Self {
    Version {
      raw: Text::new(),
      parts: [0; 4],
      has_pre: false,
      pre: Text::new(),
    }
  }

  pub fn parse(input: &str) -> Option<Self> {
    let s = input.trim();
    if s.is_empty() || s.len() > MAX_VERSION {
      return None;
    }
    let raw = Text::from_str(s)?;
    let without_build = match s.find('+') {
      Some(i) => &s[..i],
      None => s,
    };
    let (core_part, pre_part) = match without_build.find('-') {
      Some(i) => (&without_build[..i], Some(&without_build[i + 1..])),
      None => (without_build, None),
    };
    if core_part.is_empty() {
      return None;
    }
    let mut parts = [0u32; 4];
    let mut count = 0usize;
    for seg in core_part.split('.') {
      if count >= 4 || seg.is_empty() {
        return None;
      }
      let mut v: u32 = 0;
      for &b in seg.as_bytes() {
        if !b.is_ascii_digit() {
          return None;
        }
        v = v.checked_mul(10)?.checked_add((b - b'0') as u32)?;
      }
      parts[count] = v;
      count += 1;
    }
    if count == 0 {
      return None;
    }
    let mut pre = Text::new();
    let mut has_pre = false;
    if let Some(p) = pre_part {
      if p.is_empty() || p.len() > 16 {
        return None;
      }
      pre = Text::from_str(p)?;
      has_pre = true;
    }
    Some(Version { raw, parts, has_pre, pre })
  }

  pub fn as_str(&self) -> &str {
    self.raw.as_str()
  }
}

impl PartialEq for Version {
  fn eq(&self, other: &Self) -> bool {
    self.cmp(other) == Ordering::Equal
  }
}
impl Eq for Version {}

impl PartialOrd for Version {
  fn partial_cmp(&self, other: &Self) -> Option<Ordering> {
    Some(self.cmp(other))
  }
}

impl Ord for Version {
  fn cmp(&self, other: &Self) -> Ordering {
    let o = self.parts[0].cmp(&other.parts[0])
      .then(self.parts[1].cmp(&other.parts[1]))
      .then(self.parts[2].cmp(&other.parts[2]))
      .then(self.parts[3].cmp(&other.parts[3]));
    if o != Ordering::Equal {
      return o;
    }
    match (self.has_pre, other.has_pre) {
      (false, false) => Ordering::Equal,
      (false, true) => Ordering::Greater,
      (true, false) => Ordering::Less,
      (true, true) => self.pre.as_str().cmp(other.pre.as_str()),
    }
  }
}

#[derive(Clone, Copy, PartialEq, Eq)]
pub enum CondOp {
  Any,
  Eq,
  Ne,
  Lt,
  Le,
  Gt,
  Ge,
}

#[derive(Clone, Copy)]
pub struct Constraint {
  pub op: CondOp,
  pub ver: Version,
}

impl Constraint {
  pub const fn any() -> Self {
    Constraint { op: CondOp::Any, ver: Version::zero() }
  }

  pub fn matches(&self, v: &Version) -> bool {
    match self.op {
      CondOp::Any => true,
      CondOp::Eq => v.cmp(&self.ver) == Ordering::Equal,
      CondOp::Ne => v.cmp(&self.ver) != Ordering::Equal,
      CondOp::Lt => v.cmp(&self.ver) == Ordering::Less,
      CondOp::Le => v.cmp(&self.ver) != Ordering::Greater,
      CondOp::Gt => v.cmp(&self.ver) == Ordering::Greater,
      CondOp::Ge => v.cmp(&self.ver) != Ordering::Less,
    }
  }

  pub fn op_str(&self) -> &'static str {
    match self.op {
      CondOp::Any => "",
      CondOp::Eq => "==",
      CondOp::Ne => "!=",
      CondOp::Lt => "<",
      CondOp::Le => "<=",
      CondOp::Gt => ">",
      CondOp::Ge => ">=",
    }
  }

  /// Short human form without allocation, e.g. ">=1.2.0".
  pub fn describe(&self, out: &mut dyn FnMut(&[u8])) {
    if self.op != CondOp::Any {
      out(self.op_str().as_bytes());
      out(self.ver.as_str().as_bytes());
    }
  }
}

#[derive(Clone, Copy)]
pub struct Dependency {
  pub name: Text<MAX_NAME>,
  pub cons: Constraint,
}

fn is_name_byte(b: u8) -> bool {
  b.is_ascii_alphanumeric() || b == b'.' || b == b'_' || b == b'+' || b == b'-'
}

fn valid_name(s: &str) -> bool {
  !s.is_empty() && s.len() <= MAX_NAME && s.as_bytes().iter().all(|&b| is_name_byte(b))
}

fn parse_operator(s: &str) -> Option<(CondOp, &str)> {
  if let Some(rest) = s.strip_prefix(">=") {
    Some((CondOp::Ge, rest))
  } else if let Some(rest) = s.strip_prefix("<=") {
    Some((CondOp::Le, rest))
  } else if let Some(rest) = s.strip_prefix("==") {
    Some((CondOp::Eq, rest))
  } else if let Some(rest) = s.strip_prefix("!=") {
    Some((CondOp::Ne, rest))
  } else if let Some(rest) = s.strip_prefix('>') {
    Some((CondOp::Gt, rest))
  } else if let Some(rest) = s.strip_prefix('<') {
    Some((CondOp::Lt, rest))
  } else if let Some(rest) = s.strip_prefix('=') {
    Some((CondOp::Eq, rest))
  } else {
    None
  }
}

fn parse_constraint(part: &str) -> Option<Constraint> {
  let p = part.trim();
  if p.is_empty() {
    return None;
  }
  let (op, rest) = match parse_operator(p) {
    Some(x) => x,
    None => (CondOp::Eq, p),
  };
  let ver = Version::parse(rest.trim())?;
  Some(Constraint { op, ver })
}

/// Parse one dependency expression such as `libfoo >= 1.2.0`,
/// `libfoo>=1.0,<2.0`, or `libfoo (>= 1.0)`. Multiple constraints on the same
/// package are emitted as multiple entries so they are all enforced.
pub fn parse_dependency_expr(
  expr: &str,
  out: &mut [Dependency; MAX_DEPS],
  used: &mut usize,
) -> bool {
  let mut s = expr.trim();
  if s.is_empty() {
    return false;
  }
  if let Some(rest) = s.strip_prefix('(') {
    s = rest;
  }
  if let Some(rest) = s.strip_suffix(')') {
    s = rest;
  }
  let s = s.trim();
  // Package name runs until whitespace or an operator character.
  let mut split = s.len();
  for (i, b) in s.bytes().enumerate() {
    if b.is_ascii_whitespace() || b == b'<' || b == b'>' || b == b'=' || b == b'!' || b == b','
      || b == b'(' || b == b')'
    {
      split = i;
      break;
    }
  }
  let name = s[..split].trim();
  if !valid_name(name) {
    return false;
  }
  let name_text = match Text::<MAX_NAME>::from_str(name) {
    Some(t) => t,
    None => return false,
  };
  let mut rest = s[split..].trim();
  if let Some(r) = rest.strip_prefix('(') {
    rest = r.trim();
  }
  if let Some(r) = rest.strip_suffix(')') {
    rest = r.trim();
  }
  if rest.is_empty() {
    if *used >= MAX_DEPS {
      return false;
    }
    out[*used] = Dependency { name: name_text, cons: Constraint::any() };
    *used += 1;
    return true;
  }
  let mut first = true;
  let mut any = false;
  for piece in rest.split(',') {
    let p = piece.trim();
    if p.is_empty() {
      continue;
    }
    let cons = if first {
      match parse_constraint(p) {
        Some(c) => c,
        None => return false,
      }
    } else {
      match parse_constraint(p) {
        Some(c) => c,
        None => return false,
      }
    };
    first = false;
    if *used >= MAX_DEPS {
      return false;
    }
    out[*used] = Dependency { name: name_text, cons };
    *used += 1;
    any = true;
  }
  any
}

/// Parse a CLI package spec: `name`, `name@1.2.0`, `name>=1.0,<2.0`.
pub fn parse_package_spec(spec: &str) -> Option<Dependency> {
  let s = spec.trim();
  if s.is_empty() {
    return None;
  }
  if let Some(at) = s.find('@') {
    let name = s[..at].trim();
    let ver = Version::parse(&s[at + 1..])?;
    if !valid_name(name) {
      return None;
    }
    return Some(Dependency {
      name: Text::from_str(name)?,
      cons: Constraint { op: CondOp::Eq, ver },
    });
  }
  let mut deps = [Dependency {
    name: Text::new(),
    cons: Constraint::any(),
  }; MAX_DEPS];
  let mut n = 0usize;
  if !parse_dependency_expr(s, &mut deps, &mut n) || n == 0 {
    return None;
  }
  // CLI takes one constraint at a time; a range is accepted via @exact or
  // the first operator. Multiple constraints can be passed as several args.
  Some(deps[0])
}

#[derive(Clone, Copy)]
pub struct PackageRec {
  pub name: Text<MAX_NAME>,
  pub version: Version,
  pub release: u32,
  pub arch: Text<MAX_ARCH>,
  pub filename: Text<MAX_FILE>,
  pub summary: Text<MAX_SUMMARY>,
  pub deps: [Dependency; MAX_DEPS],
  pub dep_count: u8,
}

impl PackageRec {
  pub const fn new() -> Self {
    PackageRec {
      name: Text::new(),
      version: Version::zero(),
      release: 0,
      arch: Text::new(),
      filename: Text::new(),
      summary: Text::new(),
      deps: [Dependency {
        name: Text::new(),
        cons: Constraint::any(),
      }; MAX_DEPS],
      dep_count: 0,
    }
  }

  pub fn deps(&self) -> &[Dependency] {
    &self.deps[..self.dep_count as usize]
  }
}

fn parse_u32(s: &str) -> Option<u32> {
  let t = s.trim();
  if t.is_empty() {
    return None;
  }
  let mut v: u32 = 0;
  for &b in t.as_bytes() {
    if !b.is_ascii_digit() {
      return None;
    }
    v = v.checked_mul(10)?.checked_add((b - b'0') as u32)?;
  }
  Some(v)
}

/// Parse one NUP manifest block (INI style). Unknown sections are ignored so
/// `[Files]`, `[Icons]` and `[Desktop]` remain harmless.
pub fn parse_manifest(text: &str) -> Option<PackageRec> {
  let mut rec = PackageRec::new();
  let mut section = 0u8; // 1 Package, 2 Dependencies
  let mut seen_name = false;
  let mut seen_version = false;
  for raw in text.lines() {
    let line = raw.trim();
    if line.is_empty() || line.starts_with('#') || line.starts_with(';') {
      continue;
    }
    if line.starts_with('[') && line.ends_with(']') {
      let sec = line[1..line.len() - 1].trim();
      section = if sec.eq_ignore_ascii_case("Package") {
        1
      } else if sec.eq_ignore_ascii_case("Dependencies") {
        2
      } else {
        0
      };
      continue;
    }
    let Some((key, val)) = line.split_once('=') else { continue };
    let key = key.trim();
    let val = val.trim();
    if section == 1 {
      if key.eq_ignore_ascii_case("Name") {
        if !valid_name(val) {
          return None;
        }
        rec.name = Text::from_str(val)?;
        seen_name = true;
      } else if key.eq_ignore_ascii_case("Version") {
        rec.version = Version::parse(val)?;
        seen_version = true;
      } else if key.eq_ignore_ascii_case("Release") {
        rec.release = parse_u32(val).unwrap_or(0);
      } else if key.eq_ignore_ascii_case("Arch") {
        rec.arch = Text::truncated(val);
      } else if key.eq_ignore_ascii_case("File") || key.eq_ignore_ascii_case("Filename") {
        rec.filename = Text::from_str(val)?;
      } else if key.eq_ignore_ascii_case("Summary") {
        rec.summary = Text::truncated(val);
      }
    } else if section == 2 {
      let mut used = rec.dep_count as usize;
      if !parse_dependency_expr(val, &mut rec.deps, &mut used) {
        return None;
      }
      rec.dep_count = used as u8;
    }
  }
  if !seen_name || !seen_version {
    return None;
  }
  Some(rec)
}

/// Package metadata catalog built from a repository index or by scanning
/// `.nup` manifests.
#[derive(Clone, Copy)]
pub struct Catalog {
  pub recs: [PackageRec; MAX_CATALOG],
  pub len: usize,
}

impl Catalog {
  pub const fn new() -> Self {
    Catalog { recs: [PackageRec::new(); MAX_CATALOG], len: 0 }
  }

  pub fn clear(&mut self) {
    self.len = 0;
  }

  pub fn push(&mut self, rec: PackageRec) -> bool {
    if self.len >= MAX_CATALOG {
      return false;
    }
    self.recs[self.len] = rec;
    self.len += 1;
    true
  }

  /// Parse a text file made of repeated manifest blocks, each starting with
  /// `[Package]`. The optional `File=` field tells the fetcher where the
  /// package archive lives relative to the repository root.
  pub fn parse_index(&mut self, text: &str) -> usize {
    let mut starts: [usize; MAX_CATALOG] = [0; MAX_CATALOG];
    let mut count = 0usize;
    let mut offset = 0usize;
    for raw in text.split_inclusive('\n') {
      let line = raw.trim();
      if line.eq_ignore_ascii_case("[Package]") {
        if count >= MAX_CATALOG {
          break;
        }
        starts[count] = offset;
        count += 1;
      }
      offset += raw.len();
    }
    let mut added = 0usize;
    for i in 0..count {
      let end = if i + 1 < count { starts[i + 1] } else { text.len() };
      if let Some(rec) = parse_manifest(&text[starts[i]..end]) {
        if self.push(rec) {
          added += 1;
        }
      }
    }
    added
  }

  pub fn find_exact(&self, name: &str, version: &Version) -> Option<usize> {
    for i in 0..self.len {
      if self.recs[i].name.as_str() == name && self.recs[i].version == *version {
        return Some(i);
      }
    }
    None
  }

  pub fn find_highest(&self, name: &str) -> Option<usize> {
    let mut best: Option<usize> = None;
    for i in 0..self.len {
      if self.recs[i].name.as_str() != name {
        continue;
      }
      if best.map_or(true, |b| {
        self.recs[i].version > self.recs[b].version
          || (self.recs[i].version == self.recs[b].version
            && self.recs[i].release > self.recs[b].release)
      }) {
        best = Some(i);
      }
    }
    best
  }
}

#[derive(Clone, Copy)]
pub struct InstalledPkg {
  pub name: Text<MAX_NAME>,
  pub version: Version,
}

impl InstalledPkg {
  pub const fn empty() -> Self {
    InstalledPkg { name: Text::new(), version: Version::zero() }
  }
}

#[derive(Clone, Copy)]
pub struct Pin {
  pub name: Text<MAX_NAME>,
  pub version: Version,
}

#[derive(Clone, Copy)]
pub struct Req {
  pub name: Text<MAX_NAME>,
  pub cons: Constraint,
  pub requester: Text<MAX_NAME>,
}

fn root_label() -> Text<MAX_NAME> {
  Text::from_str("[root]").unwrap()
}

#[derive(Clone, Copy)]
pub struct Choice {
  pub name: Text<MAX_NAME>,
  pub version: Version,
  pub release: u32,
  pub rec: i16,
  pub is_installed_version: bool,
}

#[derive(Clone, Copy)]
pub struct PlanItem {
  pub name: Text<MAX_NAME>,
  pub version: Version,
  pub release: u32,
  pub rec_index: usize,
  pub previous: Option<Version>,
}

impl PlanItem {
  pub fn is_upgrade(&self) -> bool {
    self.previous.is_some()
  }
}

#[derive(Clone, Copy)]
pub struct Plan {
  pub items: [PlanItem; MAX_PLAN],
  pub len: usize,
  pub kept_installed: usize,
}

impl Plan {
  pub fn items(&self) -> &[PlanItem] {
    &self.items[..self.len]
  }
}

#[derive(Clone, Copy, PartialEq, Eq)]
pub enum ConflictKind {
  MissingPackage,
  NoMatchingVersion,
  DependencyCycle,
  TooComplex,
}

impl ConflictKind {
  pub fn label(&self) -> &'static str {
    match self {
      ConflictKind::MissingPackage => "依赖缺失",
      ConflictKind::NoMatchingVersion => "版本冲突",
      ConflictKind::DependencyCycle => "依赖环",
      ConflictKind::TooComplex => "依赖图过大",
    }
  }
}

#[derive(Clone, Copy)]
pub struct ConflictReq {
  pub requester: Text<MAX_NAME>,
  pub cons: Constraint,
}

impl ConflictReq {
  pub const fn empty() -> Self {
    ConflictReq { requester: Text::new(), cons: Constraint::any() }
  }
}

#[derive(Clone, Copy)]
pub struct ConflictReport {
  pub kind: ConflictKind,
  pub subject: Text<MAX_NAME>,
  pub reqs: [ConflictReq; MAX_CONFLICT_REQS],
  pub req_len: u8,
  pub installed: Option<Version>,
  pub available: [Version; MAX_AVAILABLE],
  pub avail_len: u8,
  pub cycle: [Text<MAX_NAME>; MAX_CYCLE],
  pub cycle_len: u8,
  pub roots: [Text<MAX_NAME>; MAX_ROOTS],
  pub root_len: u8,
}

impl ConflictReport {
  pub const fn new() -> Self {
    ConflictReport {
      kind: ConflictKind::MissingPackage,
      subject: Text::new(),
      reqs: [ConflictReq::empty(); MAX_CONFLICT_REQS],
      req_len: 0,
      installed: None,
      available: [Version::zero(); MAX_AVAILABLE],
      avail_len: 0,
      cycle: [Text::new(); MAX_CYCLE],
      cycle_len: 0,
      roots: [Text::new(); MAX_ROOTS],
      root_len: 0,
    }
  }

  /// Generate up to four concrete ways out of a conflict. The shell prints
  /// each as an executable command.
  pub fn suggestions(&self, catalog: &Catalog) -> SuggestionList {
    let mut list = SuggestionList::new();
    // 1. An installed package that violates the requested constraint can be
    //    removed (or upgraded); removal is the unconditionally safe option.
    if let Some(iv) = self.installed {
      let mut bad = false;
      for i in 0..self.req_len as usize {
        if !self.reqs[i].cons.matches(&iv) {
          bad = true;
          break;
        }
      }
      if bad {
        list.push(Suggestion {
          kind: SuggestionKind::RemoveInstalled,
          pkg: self.subject,
          other: Text::new(),
          version: Version::zero(),
        });
      }
    }
    // 2. Roots that disagree can be installed separately: keep one, drop the
    //    other with `--drop`.
    if self.root_len as usize >= 2 {
      for i in 0..self.root_len as usize {
        for j in 0..self.root_len as usize {
          if i == j {
            continue;
          }
          if !list.push(Suggestion {
            kind: SuggestionKind::DropRoot,
            pkg: self.roots[i],
            other: self.roots[j],
            version: Version::zero(),
          }) {
            break;
          }
          if list.len >= MAX_SUGGESTIONS {
            break;
          }
        }
        if list.len >= MAX_SUGGESTIONS {
          break;
        }
      }
    }
    // 3. A dependency package might have another release whose dependency on
    //    the subject is compatible with all the other requirements.
    if list.len < MAX_SUGGESTIONS {
      'outer: for ri in 0..self.req_len as usize {
        let req = self.reqs[ri];
        if req.requester.is_empty() || req.requester.as_str() == "[root]" {
          continue;
        }
        let requester = req.requester;
        for ci in 0..catalog.len {
          let rec = &catalog.recs[ci];
          if rec.name != requester {
            continue;
          }
          if !self.candidate_provider_compatible(catalog, ci, &requester) {
            continue;
          }
          if list.push(Suggestion {
            kind: SuggestionKind::ChangeRequester,
            pkg: requester,
            other: self.subject,
            version: rec.version,
          }) {
            if list.len >= MAX_SUGGESTIONS {
              break 'outer;
            }
            break;
          }
        }
      }
    }
    list
  }

  fn candidate_provider_compatible(&self, catalog: &Catalog, provider_idx: usize, requester: &Text<MAX_NAME>) -> bool {
    // Candidate provider's own requirement on `subject` (if any) plus every
    // requirement whose requester is not `requester` must share at least one
    // version of `subject` in the catalog. No requirement on subject in the
    // candidate means it is trivially compatible.
    let rec = &catalog.recs[provider_idx];
    let mut candidate_constraints = [Constraint::any(); MAX_DEPS];
    let mut cc_len = 0usize;
    let mut depends = false;
    for d in rec.deps() {
      if d.name == self.subject {
        depends = true;
        if cc_len < MAX_DEPS {
          candidate_constraints[cc_len] = d.cons;
          cc_len += 1;
        }
      }
    }
    if depends && cc_len == 0 {
      return false;
    }
    for si in 0..catalog.len {
      let srec = &catalog.recs[si];
      if srec.name != self.subject {
        continue;
      }
      let mut ok = true;
      for c in &candidate_constraints[..cc_len] {
        if !c.matches(&srec.version) {
          ok = false;
          break;
        }
      }
      if !ok {
        continue;
      }
      for r in 0..self.req_len as usize {
        if self.reqs[r].requester == *requester {
          continue;
        }
        if !self.reqs[r].cons.matches(&srec.version) {
          ok = false;
          break;
        }
      }
      if ok {
        return true;
      }
    }
    false
  }
}

#[derive(Clone, Copy, PartialEq, Eq)]
pub enum SuggestionKind {
  RemoveInstalled,
  DropRoot,
  ChangeRequester,
}

#[derive(Clone, Copy)]
pub struct Suggestion {
  pub kind: SuggestionKind,
  pub pkg: Text<MAX_NAME>,
  pub other: Text<MAX_NAME>,
  pub version: Version,
}

impl Suggestion {
  pub const fn empty() -> Self {
    Suggestion {
      kind: SuggestionKind::DropRoot,
      pkg: Text::new(),
      other: Text::new(),
      version: Version::zero(),
    }
  }
}

#[derive(Clone, Copy)]
pub struct SuggestionList {
  pub items: [Suggestion; MAX_SUGGESTIONS],
  pub len: usize,
}

impl SuggestionList {
  pub const fn new() -> Self {
    SuggestionList { items: [Suggestion::empty(); MAX_SUGGESTIONS], len: 0 }
  }

  fn push(&mut self, s: Suggestion) -> bool {
    if self.len >= MAX_SUGGESTIONS {
      return false;
    }
    // Avoid duplicates (same kind and package pair/version).
    for i in 0..self.len {
      let o = self.items[i];
      if o.kind == s.kind && o.pkg == s.pkg && o.other == s.other && o.version == s.version {
        return false;
      }
    }
    self.items[self.len] = s;
    self.len += 1;
    true
  }

  pub fn items(&self) -> &[Suggestion] {
    &self.items[..self.len]
  }
}

struct Solver<'a> {
  catalog: &'a Catalog,
  installed: &'a [InstalledPkg],
  roots: &'a [Dependency],
  pins: &'a [Pin],
  reqs: [Req; MAX_REQS],
  req_len: usize,
  chosen: [Choice; MAX_CATALOG + MAX_INSTALLED],
  chosen_len: usize,
  last_error: Option<ConflictReport>,
}

impl<'a> Solver<'a> {
  fn new(
    catalog: &'a Catalog,
    installed: &'a [InstalledPkg],
    roots: &'a [Dependency],
    pins: &'a [Pin],
  ) -> Self {
    Solver {
      catalog,
      installed,
      roots,
      pins,
      reqs: [Req {
        name: Text::new(),
        cons: Constraint::any(),
        requester: Text::new(),
      }; MAX_REQS],
      req_len: 0,
      chosen: [Choice {
        name: Text::new(),
        version: Version::zero(),
        release: 0,
        rec: -1,
        is_installed_version: false,
      }; MAX_CATALOG + MAX_INSTALLED],
      chosen_len: 0,
      last_error: None,
    }
  }

  fn installed_version(&self, name: &str) -> Option<Version> {
    for i in 0..self.installed.len().min(MAX_INSTALLED) {
      if self.installed[i].name.as_str() == name {
        return Some(self.installed[i].version);
      }
    }
    None
  }

  fn choice_index(&self, name: &str) -> Option<usize> {
    for i in 0..self.chosen_len {
      if self.chosen[i].name.as_str() == name {
        return Some(i);
      }
    }
    None
  }

  fn push_req(&mut self, name: Text<MAX_NAME>, cons: Constraint, requester: Text<MAX_NAME>) -> bool {
    if self.req_len >= MAX_REQS {
      self.last_error = Some(self.make_conflict(name, ConflictKind::TooComplex));
      return false;
    }
    self.reqs[self.req_len] = Req { name, cons, requester };
    self.req_len += 1;
    true
  }

  fn make_conflict(&self, name: Text<MAX_NAME>, kind: ConflictKind) -> ConflictReport {
    let mut rep = ConflictReport::new();
    rep.kind = kind;
    rep.subject = name;
    let mut rr = 0usize;
    let mut seen_versions: [Version; MAX_AVAILABLE] = [Version::zero(); MAX_AVAILABLE];
    let mut av = 0usize;
    for i in 0..self.req_len {
      if self.reqs[i].name != name || rr >= MAX_CONFLICT_REQS {
        continue;
      }
      // Merge duplicate (requester, constraint) pairs.
      let mut dup = false;
      for j in 0..rr {
        if rep.reqs[j].requester == self.reqs[i].requester
          && rep.reqs[j].cons.op == self.reqs[i].cons.op
          && rep.reqs[j].cons.ver == self.reqs[i].cons.ver
        {
          dup = true;
          break;
        }
      }
      if !dup {
        rep.reqs[rr] = ConflictReq { requester: self.reqs[i].requester, cons: self.reqs[i].cons };
        rr += 1;
      }
    }
    rep.req_len = rr as u8;
    rep.installed = self.installed_version(name.as_str());
    for i in 0..self.catalog.len {
      let rec = &self.catalog.recs[i];
      if rec.name != name {
        continue;
      }
      if seen_versions[..av].iter().any(|v| *v == rec.version) {
        continue;
      }
      if av >= MAX_AVAILABLE {
        break;
      }
      // Insert keeping descending version order.
      let mut pos = av;
      while pos > 0 && seen_versions[pos - 1] < rec.version {
        seen_versions[pos] = seen_versions[pos - 1];
        pos -= 1;
      }
      seen_versions[pos] = rec.version;
      av += 1;
    }
    rep.available = seen_versions;
    rep.avail_len = av as u8;
    let mut rn = 0usize;
    for r in self.roots.iter().take(MAX_ROOTS) {
      let mut dup = false;
      for i in 0..rn {
        if rep.roots[i] == r.name {
          dup = true;
          break;
        }
      }
      if !dup {
        rep.roots[rn] = r.name;
        rn += 1;
      }
    }
    rep.root_len = rn as u8;
    rep
  }

  fn check_chosen_against_reqs(&self) -> Result<(), ConflictReport> {
    for i in 0..self.req_len {
      let r = self.reqs[i];
      if let Some(ci) = self.choice_index(r.name.as_str()) {
        if !r.cons.matches(&self.chosen[ci].version) {
          return Err(self.make_conflict(r.name, ConflictKind::NoMatchingVersion));
        }
      }
    }
    Ok(())
  }

  fn choose_candidates(&self, name: Text<MAX_NAME>, out: &mut [Choice; MAX_CATALOG + 1]) -> usize {
    let mut n = 0usize;
    let installed_v = self.installed_version(name.as_str());
    // Pin overrides normal candidate selection.
    let pin_v = self
      .pins
      .iter()
      .find(|p| p.name == name)
      .map(|p| p.version);

    let mut all_reqs_match = |v: &Version| -> bool {
      for i in 0..self.req_len {
        if self.reqs[i].name == name && !self.reqs[i].cons.matches(v) {
          return false;
        }
      }
      true
    };

    if let Some(pv) = pin_v {
      if !all_reqs_match(&pv) {
        return 0;
      }
      let rec = self.catalog.find_exact(name.as_str(), &pv);
      if installed_v == Some(pv) || rec.is_some() {
        out[n] = Choice {
          name,
          version: pv,
          release: rec.map_or(0, |i| self.catalog.recs[i].release),
          rec: rec.map_or(-1, |i| i as i16),
          is_installed_version: installed_v == Some(pv),
        };
        n += 1;
      }
      return n;
    }

    // Installed version comes first so it is kept unless a constraint forces
    // an upgrade. It is also a candidate for downgrade only when a range
    // explicitly matches it.
    if let Some(iv) = installed_v {
      if all_reqs_match(&iv) {
        let rec = self.catalog.find_exact(name.as_str(), &iv);
        out[n] = Choice {
          name,
          version: iv,
          release: rec.map_or(0, |i| self.catalog.recs[i].release),
          rec: rec.map_or(-1, |i| i as i16),
          is_installed_version: true,
        };
        n += 1;
      }
    }

    // Collect catalog records with this name that satisfy every requirement,
    // ordered by version desc then release desc. Bounded small so insertion
    // sort is cheap and deterministic.
    let mut candidates: [usize; MAX_CATALOG] = [0; MAX_CATALOG];
    let mut cn = 0usize;
    for i in 0..self.catalog.len {
      let rec = &self.catalog.recs[i];
      if rec.name != name || !all_reqs_match(&rec.version) {
        continue;
      }
      // Never silently downgrade an installed package: a requirement that
      // only older releases satisfy is a conflict the user must resolve
      // (remove, or pin explicitly with --pin).
      if let Some(iv) = installed_v {
        if rec.version < iv {
          continue;
        }
      }
      // Skip the exact installed version already added above.
      if installed_v == Some(rec.version) {
        continue;
      }
      if cn >= MAX_CATALOG || n >= MAX_CATALOG {
        break;
      }
      candidates[cn] = i;
      cn += 1;
    }
    for a in 1..cn {
      let idx = candidates[a];
      let mut b = a;
      while b > 0 {
        let prev = candidates[b - 1];
        let better = self.catalog.recs[idx].version > self.catalog.recs[prev].version
          || (self.catalog.recs[idx].version == self.catalog.recs[prev].version
            && self.catalog.recs[idx].release > self.catalog.recs[prev].release);
        if !better {
          break;
        }
        candidates[b] = candidates[b - 1];
        b -= 1;
      }
      candidates[b] = idx;
    }
    for k in 0..cn {
      if n >= MAX_CATALOG + 1 {
        break;
      }
      let i = candidates[k];
      let rec = &self.catalog.recs[i];
      out[n] = Choice {
        name,
        version: rec.version,
        release: rec.release,
        rec: i as i16,
        is_installed_version: false,
      };
      n += 1;
    }
    n
  }

  fn pick_unresolved(&self) -> Option<Text<MAX_NAME>> {
    for i in 0..self.req_len {
      if self.choice_index(self.reqs[i].name.as_str()).is_none() {
        return Some(self.reqs[i].name);
      }
    }
    None
  }

  fn finish(&mut self) -> Result<Plan, ConflictReport> {
    // Topological sort with cycle detection over the selected graph.
    let total = self.chosen_len;
    let mut state = [0u8; MAX_CATALOG + MAX_INSTALLED];
    let mut order = [0usize; MAX_CATALOG + MAX_INSTALLED];
    let mut order_len = 0usize;
    let mut stack = [0usize; MAX_CATALOG + MAX_INSTALLED];
    let mut stack_len = 0usize;
    for start in 0..total {
      if state[start] != 0 {
        continue;
      }
      if let Err(rep) = self.visit(start, &mut state, &mut order, &mut order_len, &mut stack, &mut stack_len) {
        return Err(rep);
      }
    }

    let mut plan = Plan {
      items: [PlanItem {
        name: Text::new(),
        version: Version::zero(),
        release: 0,
        rec_index: 0,
        previous: None,
      }; MAX_PLAN],
      len: 0,
      kept_installed: 0,
    };
    for oi in 0..order_len {
      let c = self.chosen[order[oi]];
      let inst = self.installed_version(c.name.as_str());
      if inst == Some(c.version) {
        plan.kept_installed += 1;
        continue;
      }
      if c.rec < 0 || plan.len >= MAX_PLAN {
        if inst.is_some() {
          plan.kept_installed += 1;
        }
        continue;
      }
      let rec = &self.catalog.recs[c.rec as usize];
      plan.items[plan.len] = PlanItem {
        name: c.name,
        version: c.version,
        release: rec.release,
        rec_index: c.rec as usize,
        previous: inst,
      };
      plan.len += 1;
    }
    Ok(plan)
  }

  fn visit(
    &self,
    idx: usize,
    state: &mut [u8; MAX_CATALOG + MAX_INSTALLED],
    order: &mut [usize; MAX_CATALOG + MAX_INSTALLED],
    order_len: &mut usize,
    stack: &mut [usize; MAX_CATALOG + MAX_INSTALLED],
    stack_len: &mut usize,
  ) -> Result<(), ConflictReport> {
    state[idx] = 1;
    stack[*stack_len] = idx;
    *stack_len += 1;
    let c = self.chosen[idx];
    if c.rec >= 0 {
      let dep_len = self.catalog.recs[c.rec as usize].dep_count as usize;
      for d in 0..dep_len {
        let dep_name = self.catalog.recs[c.rec as usize].deps[d].name;
        let Some(di) = self.choice_index(dep_name.as_str()) else { continue };
        if state[di] == 0 {
          self.visit(di, state, order, order_len, stack, stack_len)?;
        } else if state[di] == 1 {
          // Reconstruct the cycle from the active stack.
          let mut rep = self.make_conflict(dep_name, ConflictKind::DependencyCycle);
          let mut start = 0usize;
          for s in 0..*stack_len {
            if stack[s] == di {
              start = s;
              break;
            }
          }
          let mut cl = 0usize;
          for s in start..*stack_len {
            if cl < MAX_CYCLE {
              rep.cycle[cl] = self.chosen[stack[s]].name;
              cl += 1;
            }
          }
          if cl < MAX_CYCLE {
            rep.cycle[cl] = dep_name;
            cl += 1;
          }
          rep.cycle_len = cl as u8;
          return Err(rep);
        }
      }
    }
    *stack_len -= 1;
    state[idx] = 2;
    order[*order_len] = idx;
    *order_len += 1;
    Ok(())
  }

  fn dfs(&mut self, depth: usize) -> Result<Plan, ConflictReport> {
    if depth > MAX_CATALOG + MAX_INSTALLED {
      return Err(self.make_conflict(Text::new(), ConflictKind::TooComplex));
    }
    if let Err(rep) = self.check_chosen_against_reqs() {
      return Err(rep);
    }
    let Some(name) = self.pick_unresolved() else {
      return self.finish();
    };
    let mut cands = [Choice {
      name: Text::new(),
      version: Version::zero(),
      release: 0,
      rec: -1,
      is_installed_version: false,
    }; MAX_CATALOG + 1];
    let cn = self.choose_candidates(name, &mut cands);
    if cn == 0 {
      // Missing entirely versus present but no compatible version.
      let exists = self.installed_version(name.as_str()).is_some()
        || self.catalog.recs[..self.catalog.len].iter().any(|r| r.name == name);
      let kind = if exists { ConflictKind::NoMatchingVersion } else { ConflictKind::MissingPackage };
      return Err(self.make_conflict(name, kind));
    }
    let mut first_err: Option<ConflictReport> = None;
    for ci in 0..cn {
      let cand = cands[ci];
      if self.chosen_len >= self.chosen.len() {
        break;
      }
      let req_mark = self.req_len;
      let choice_pos = self.chosen_len;
      self.chosen[self.chosen_len] = cand;
      self.chosen_len += 1;
      let mut ok = true;
      if cand.rec >= 0 {
        let dep_len = self.catalog.recs[cand.rec as usize].dep_count as usize;
        for d in 0..dep_len {
          let dep = self.catalog.recs[cand.rec as usize].deps[d];
          if !self.push_req(dep.name, dep.cons, cand.name) {
            ok = false;
            break;
          }
        }
      }
      if ok {
        match self.dfs(depth + 1) {
          Ok(plan) => return Ok(plan),
          Err(rep) => {
            if first_err.is_none() {
              first_err = Some(rep);
            }
          }
        }
      } else if first_err.is_none() {
        first_err = self.last_error.clone();
      }
      self.req_len = req_mark;
      self.chosen_len = choice_pos;
    }
    Err(first_err.unwrap_or_else(|| self.make_conflict(name, ConflictKind::NoMatchingVersion)))
  }
}

/// Solve a transaction. `roots` are requested packages/specs, `pins` force an
/// exact version (for `--pin name=version`), and `installed` is the current
/// package database. Packages already installed at a satisfying version are
/// kept; missing or conflicting dependencies are pulled from `catalog`.
pub fn resolve(
  catalog: &Catalog,
  installed: &[InstalledPkg],
  roots: &[Dependency],
  pins: &[Pin],
) -> Result<Plan, ConflictReport> {
  let mut s = Solver::new(catalog, installed, roots, pins);
  for r in roots {
    if !s.push_req(r.name, r.cons, root_label()) {
      return Err(s.last_error.clone().unwrap_or_else(|| s.make_conflict(r.name, ConflictKind::TooComplex)));
    }
  }
  // Installed packages pin their own built versions and pull their known
  // dependencies into the requirement set so upgrades cannot silently break
  // them. Catalog metadata is used when it knows the installed release.
  for inst in installed.iter().take(MAX_INSTALLED) {
    if let Some(idx) = catalog.find_exact(inst.name.as_str(), &inst.version) {
      let dep_len = catalog.recs[idx].dep_count as usize;
      for d in 0..dep_len {
        let dep = catalog.recs[idx].deps[d];
        if !s.push_req(dep.name, dep.cons, inst.name) {
          return Err(s.last_error.clone().unwrap_or_else(|| s.make_conflict(dep.name, ConflictKind::TooComplex)));
        }
      }
    }
  }
  let res = s.dfs(0);
  res
}
