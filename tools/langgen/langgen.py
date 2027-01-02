#!/usr/bin/env python3
"""Novus OS - UI language packs.

`strings*.toml` holds the Simplified Chinese source strings and their
English translations. `packs/<code>.toml` holds additional language packs
(keys are the same Chinese source strings). This script writes one unified,
sorted pack registry for C (the renderer and kernel look up the active
pack at draw time) and for Rust (the apps use the same packs for inline
labels and text measurement).

Pack order is fixed so the numeric ids match `graphics/nd_lang.h`:
    0 zh-CN, 1 en-US, 2 ja-JP, 3 zh-TW

The output is committed; the build does not depend on Python.

Usage:
    python3 tools/langgen/langgen.py            # write the tables
    python3 tools/langgen/langgen.py --check    # fail if they are stale
"""

import glob
import os
import sys

try:
    import tomllib
except ModuleNotFoundError:  # Python < 3.11
    import tomli as tomllib

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
SRC_GLOB = os.path.join(HERE, "strings*.toml")
PACK_GLOB = os.path.join(HERE, "packs", "*.toml")
OUT_C = os.path.join(ROOT, "graphics", "nd_lang_dict.c")
OUT_RS = os.path.join(ROOT, "apps", "src", "lang_dict.rs")


def c_escape(s):
    return s.replace("\\", "\\\\").replace('"', '\\"')


def rs_escape(s):
    return s.replace("\\", "\\\\").replace('"', '\\"')


def sort_pairs(pairs, label):
    pairs = sorted(pairs, key=lambda p: p[0].encode("utf-8"))
    seen = set()
    for key, _ in pairs:
        if key in seen:
            raise SystemExit("langgen: duplicate %s key: %s" % (label, key))
        seen.add(key)
    return pairs


def load_pairs():
    pairs = []
    for path in sorted(glob.glob(SRC_GLOB)):
        with open(path, "rb") as fh:
            doc = tomllib.load(fh)
        pairs.extend((e["zh"], e["en"]) for e in doc.get("string", []))
    # Both consumers binary-search by UTF-8 bytes, so sort the same way.
    return sort_pairs(pairs, "source")


def load_packs(en_pairs):
    """Return all packs in numeric-id order, each a dict with metadata."""
    extra = {}
    for path in sorted(glob.glob(PACK_GLOB)):
        with open(path, "rb") as fh:
            doc = tomllib.load(fh)
        meta = doc.get("pack", {})
        code = meta.get("code", "")
        native = meta.get("native", "")
        english = meta.get("english", "")
        if not code or not native or not english:
            raise SystemExit("langgen: %s: [pack] needs code/native/english" % path)
        if code in ("zh-CN", "en-US"):
            raise SystemExit("langgen: %s: base pack %s is generated" % (path, code))
        if code in extra:
            raise SystemExit("langgen: duplicate pack code: " + code)
        pairs = []
        for e in doc.get("string", []):
            key = e.get("zh", "")
            text = e.get("text", "")
            if not key or not text:
                raise SystemExit("langgen: %s: empty zh/text entry" % path)
            pairs.append((key, text))
        extra[code] = {
            "code": code,
            "native": native,
            "english": english,
            "pairs": sort_pairs(pairs, "pack " + code),
        }
    order = ["zh-CN", "en-US"] + sorted(extra)
    packs = [
        {"code": "zh-CN", "native": "简体中文", "english": "Chinese (Simplified)", "pairs": []},
        {"code": "en-US", "native": "English", "english": "English", "pairs": en_pairs},
    ]
    for code in sorted(extra):
        packs.append(extra[code])
    expected = ["zh-CN", "en-US", "ja-JP", "zh-TW"]
    if order != expected:
        raise SystemExit(
            "langgen: pack order %r != %r (update graphics/nd_lang.h ids)"
            % (order, expected)
        )
    return packs


def array_name(code):
    return "g_pairs_" + code.replace("-", "_").lower()


def macro_name(code):
    return "ND_" + code.replace("-", "_").upper() + "_COUNT"


def gen_c(packs):
    out = []
    out.append("/**")
    out.append(" * Novus OS - unified UI language pack registry (generated).")
    out.append(" *")
    out.append(" * Sources: tools/langgen/strings*.toml (en-US) and")
    out.append(" * tools/langgen/packs/<code>.toml (additional packs). Keys are the")
    out.append(" * Simplified Chinese source strings, sorted by UTF-8 bytes so lookup")
    out.append(" * is a binary search. Pack order matches graphics/nd_lang.h.")
    out.append(" */")
    out.append("")
    out.append('#include "nd_lang.h"')
    out.append("#include <assert.h>")
    out.append("#include <stddef.h>")
    out.append("")
    out.append("#if ND_LANG_COUNT != %d" % len(packs))
    out.append('#error "langgen: update ND_LANG_COUNT and pack ids in graphics/nd_lang.h"')
    out.append("#endif")
    out.append("")
    out.append("typedef struct {")
    out.append("  const char * const zh;")
    out.append("  const char * const en;")
    out.append("} nd_lang_pair_t;")
    out.append("")
    out.append("typedef struct {")
    out.append("  const char * const code;")
    out.append("  const char * const native;")
    out.append("  const char * const english;")
    out.append("  const nd_lang_pair_t * const pairs;")
    out.append("  const size_t count;")
    out.append("} nd_lang_pack_t;")
    out.append("")
    for idx, pack in enumerate(packs):
        if idx == 0:
            continue
        name = "g_pairs" if pack["code"] == "en-US" else array_name(pack["code"])
        out.append("static const nd_lang_pair_t %s[] = {" % name)
        for key, text in pack["pairs"]:
            out.append('  {"%s", "%s"},' % (c_escape(key), c_escape(text)))
        out.append("};")
        if pack["code"] == "en-US":
            out.append("#define ND_PAIR_COUNT ((size_t)(sizeof(g_pairs) / sizeof(g_pairs[0])))")
        else:
            out.append("#define %s ((size_t)(sizeof(%s) / sizeof(%s[0])))"
                       % (macro_name(pack["code"]), name, name))
        out.append("")
    out.append("static const nd_lang_pack_t g_packs[ND_LANG_COUNT] = {")
    for idx, pack in enumerate(packs):
        code = pack["code"]
        if idx == 0:
            pairs_expr, count_expr = "NULL", "0u"
        elif code == "en-US":
            pairs_expr, count_expr = "g_pairs", "ND_PAIR_COUNT"
        else:
            pairs_expr, count_expr = array_name(code), macro_name(code)
        out.append('  {"%s", "%s", "%s", %s, %s},' % (
            c_escape(code), c_escape(pack["native"]), c_escape(pack["english"]),
            pairs_expr, count_expr))
    out.append("};")
    out.append("")
    out.append("#define ND_PACK_COUNT ((size_t)(sizeof(g_packs) / sizeof(g_packs[0])))")
    out.append("")
    out.append("static int pair_cmp(const char *a, const char *b) {")
    out.append("  const unsigned char *pa = (const unsigned char *)a;")
    out.append("  const unsigned char *pb = (const unsigned char *)b;")
    out.append("")
    out.append("  while (*pa != 0 && *pa == *pb) {")
    out.append("    pa++;")
    out.append("    pb++;")
    out.append("  }")
    out.append("  return (int)*pa - (int)*pb;")
    out.append("}")
    out.append("")
    out.append("static int code_ieq(const char *a, const char *b) {")
    out.append("  while (*a != 0 && *b != 0) {")
    out.append("    unsigned char ca = (unsigned char)*a;")
    out.append("    unsigned char cb = (unsigned char)*b;")
    out.append("")
    out.append("    if (ca >= 'A' && ca <= 'Z') ca = (unsigned char)(ca - 'A' + 'a');")
    out.append("    if (cb >= 'A' && cb <= 'Z') cb = (unsigned char)(cb - 'A' + 'a');")
    out.append("    if (ca != cb) {")
    out.append("      return 0;")
    out.append("    }")
    out.append("    a++;")
    out.append("    b++;")
    out.append("  }")
    out.append("  return *a == 0 && *b == 0;")
    out.append("}")
    out.append("")
    out.append("/* Half-open binary search: the upper bound is a count, never a key. */")
    out.append("static const char *pack_lookup(const nd_lang_pair_t *pairs, size_t count,")
    out.append("                               const char *zh) {")
    out.append("  size_t lo = 0u;")
    out.append("  size_t hi = count;")
    out.append("")
    out.append("  if (pairs == NULL || zh == NULL) {")
    out.append("    return NULL;")
    out.append("  }")
    out.append("  while (lo < hi) {")
    out.append("    size_t mid = lo + (hi - lo) / 2u;")
    out.append("    int c = pair_cmp(zh, pairs[mid].zh);")
    out.append("")
    out.append("    if (c == 0) {")
    out.append("      return pairs[mid].en;")
    out.append("    }")
    out.append("    if (c < 0) {")
    out.append("      hi = mid;")
    out.append("    } else {")
    out.append("      lo = mid + 1u;")
    out.append("    }")
    out.append("  }")
    out.append("  return NULL;")
    out.append("}")
    out.append("")
    out.append("static const nd_lang_pack_t *pack_at(UINT32 lang) {")
    out.append("  if (lang >= (UINT32)ND_PACK_COUNT) {")
    out.append("    return NULL;")
    out.append("  }")
    out.append("  return &g_packs[lang];")
    out.append("}")
    out.append("")
    out.append("UINT32 nd_lang_pack_count(void) { return (UINT32)ND_PACK_COUNT; }")
    out.append("")
    out.append("const char *nd_lang_pack_code(UINT32 lang) {")
    out.append("  const nd_lang_pack_t *p = pack_at(lang);")
    out.append("")
    out.append("  return (p != NULL) ? p->code : NULL;")
    out.append("}")
    out.append("")
    out.append("const char *nd_lang_pack_native(UINT32 lang) {")
    out.append("  const nd_lang_pack_t *p = pack_at(lang);")
    out.append("")
    out.append("  return (p != NULL) ? p->native : NULL;")
    out.append("}")
    out.append("")
    out.append("const char *nd_lang_pack_english(UINT32 lang) {")
    out.append("  const nd_lang_pack_t *p = pack_at(lang);")
    out.append("")
    out.append("  return (p != NULL) ? p->english : NULL;")
    out.append("}")
    out.append("")
    out.append("/* Resolve a locale code such as \"ja-JP\", \"ja\", \"zh-TW\" or \"en-US\". */")
    out.append("UINT32 nd_lang_by_code(const char *code) {")
    out.append("  size_t i;")
    out.append("")
    out.append("  if (code == NULL || *code == 0) {")
    out.append("    return ND_LANG_COUNT;")
    out.append("  }")
    out.append("  for (i = 0u; i < ND_PACK_COUNT; i++) {")
    out.append("    if (code_ieq(code, g_packs[i].code)) {")
    out.append("      return (UINT32)i;")
    out.append("    }")
    out.append("  }")
    out.append("  if (code_ieq(code, \"zh\") || code_ieq(code, \"zh-cn\") ||")
    out.append("      code_ieq(code, \"zh-hans\")) {")
    out.append("    return ND_LANG_ZH;")
    out.append("  }")
    out.append("  if (code_ieq(code, \"en\") || code_ieq(code, \"en-us\") ||")
    out.append("      code_ieq(code, \"en-gb\")) {")
    out.append("    return ND_LANG_EN;")
    out.append("  }")
    out.append("  if (code_ieq(code, \"ja\") || code_ieq(code, \"ja-jp\")) {")
    out.append("    return ND_LANG_JA;")
    out.append("  }")
    out.append("  if (code_ieq(code, \"zh-tw\") || code_ieq(code, \"zh-hant\") ||")
    out.append("      code_ieq(code, \"zh-hk\") || code_ieq(code, \"zh-mo\")) {")
    out.append("    return ND_LANG_ZH_TW;")
    out.append("  }")
    out.append("  return ND_LANG_COUNT;")
    out.append("}")
    out.append("")
    out.append("/* Translate a Chinese source string through one pack, then the en-US")
    out.append(" * pack, then hand the source back so the UI never blanks. */")
    out.append("const char *nd_lang_translate(UINT32 lang, const char *zh) {")
    out.append("  const nd_lang_pack_t *p;")
    out.append("  const char *t;")
    out.append("")
    out.append("  if (zh == NULL) {")
    out.append("    return NULL;")
    out.append("  }")
    out.append("  if (lang >= ND_LANG_COUNT || lang == ND_LANG_ZH) {")
    out.append("    return zh;")
    out.append("  }")
    out.append("  p = &g_packs[lang];")
    out.append("  t = pack_lookup(p->pairs, p->count, zh);")
    out.append("  if (t != NULL) {")
    out.append("    return t;")
    out.append("  }")
    out.append("  if (lang != ND_LANG_EN) {")
    out.append("    p = &g_packs[ND_LANG_EN];")
    out.append("    t = pack_lookup(p->pairs, p->count, zh);")
    out.append("    if (t != NULL) {")
    out.append("      return t;")
    out.append("    }")
    out.append("  }")
    out.append("  return zh;")
    out.append("}")
    out.append("")
    out.append("/* Legacy English lookup: translated text or the source unchanged. */")
    out.append("const char *nd_lang_lookup(const char *zh) {")
    out.append("  return nd_lang_translate(ND_LANG_EN, zh);")
    out.append("}")
    out.append("")
    out.append("#if defined(static_assert)")
    out.append('static_assert(ND_PAIR_COUNT > 0, "language table must not be empty");')
    out.append("#endif")
    out.append("")
    return "\n".join(out)


def gen_rs(packs):
    out = []
    out.append("//! Unified UI language pack registry (generated).")
    out.append("//!")
    out.append("//! Sources: tools/langgen/strings*.toml (en-US) and")
    out.append("//! tools/langgen/packs/<code>.toml (additional packs). Entries are sorted by")
    out.append("//! UTF-8 bytes; pack order matches graphics/nd_lang.h.")
    out.append("")
    out.append("#[derive(Clone, Copy)]")
    out.append("#[allow(dead_code)]")
    out.append("pub struct Pack {")
    out.append("    pub code: &'static str,")
    out.append("    pub native: &'static str,")
    out.append("    pub english: &'static str,")
    out.append("    pub pairs: &'static [(&'static str, &'static str)],")
    out.append("}")
    out.append("")
    for idx, pack in enumerate(packs):
        if idx == 0:
            continue
        name = "EN_PAIRS" if pack["code"] == "en-US" else (
            pack["code"].replace("-", "_").upper() + "_PAIRS")
        out.append("static %s: &[(&str, &str)] = &[" % name)
        for key, text in pack["pairs"]:
            out.append('    ("%s", "%s"),' % (rs_escape(key), rs_escape(text)))
        out.append("];")
        out.append("")
    out.append("pub static PACKS: &[Pack] = &[")
    for idx, pack in enumerate(packs):
        code = pack["code"]
        if idx == 0:
            pairs_expr = "&[]"
        elif code == "en-US":
            pairs_expr = "EN_PAIRS"
        else:
            pairs_expr = code.replace("-", "_").upper() + "_PAIRS"
        out.append('    Pack { code: "%s", native: "%s", english: "%s", pairs: %s },'
                   % (rs_escape(code), rs_escape(pack["native"]),
                      rs_escape(pack["english"]), pairs_expr))
    out.append("];")
    out.append("")
    out.append("#[allow(dead_code)]")
    out.append("pub fn pack_count() -> usize {")
    out.append("    PACKS.len()")
    out.append("}")
    out.append("")
    out.append("#[allow(dead_code)]")
    out.append("pub fn pack(index: usize) -> Option<&'static Pack> {")
    out.append("    PACKS.get(index)")
    out.append("}")
    out.append("")
    out.append("#[allow(dead_code)]")
    out.append("pub fn entries(lang: u32) -> &'static [(&'static str, &'static str)] {")
    out.append("    match PACKS.get(lang as usize) {")
    out.append("        Some(p) => p.pairs,")
    out.append("        None => &[],")
    out.append("    }")
    out.append("}")
    out.append("")
    out.append("fn lookup_in_pairs(pairs: &[(&'static str, &'static str)], s: &str) -> Option<&'static str> {")
    out.append("    let key = s.as_bytes();")
    out.append("    let mut lo = 0usize;")
    out.append("    let mut hi = pairs.len();")
    out.append("")
    out.append("    while lo < hi {")
    out.append("        let mid = (lo + hi) / 2;")
    out.append("        let zh = pairs[mid].0.as_bytes();")
    out.append("        match zh.cmp(key) {")
    out.append("            core::cmp::Ordering::Equal => return Some(pairs[mid].1),")
    out.append("            core::cmp::Ordering::Less => lo = mid + 1,")
    out.append("            core::cmp::Ordering::Greater => hi = mid,")
    out.append("        }")
    out.append("    }")
    out.append("    None")
    out.append("}")
    out.append("")
    out.append("#[allow(dead_code)]")
    out.append("pub fn lookup_in(lang: u32, s: &str) -> Option<&'static str> {")
    out.append("    lookup_in_pairs(entries(lang), s)")
    out.append("}")
    out.append("")
    out.append("/* Requested pack -> en-US pack -> source string. */")
    out.append("#[allow(dead_code)]")
    out.append("pub fn translate<'a>(lang: u32, s: &'a str) -> &'a str {")
    out.append("    if lang == 0 || lang as usize >= PACKS.len() {")
    out.append("        return s;")
    out.append("    }")
    out.append("    if let Some(t) = lookup_in(lang, s) {")
    out.append("        return t;")
    out.append("    }")
    out.append("    if lang != 1 {")
    out.append("        if let Some(t) = lookup_in(1, s) {")
    out.append("            return t;")
    out.append("        }")
    out.append("    }")
    out.append("    s")
    out.append("}")
    out.append("")
    out.append("/* Legacy English lookup: translated text or None. */")
    out.append("#[allow(dead_code)]")
    out.append("pub fn lookup(s: &str) -> Option<&'static str> {")
    out.append("    lookup_in(1, s)")
    out.append("}")
    out.append("")
    out.append("#[allow(dead_code)]")
    out.append("pub fn len() -> usize {")
    out.append("    entries(1).len()")
    out.append("}")
    out.append("")
    out.append("#[allow(dead_code)]")
    out.append("pub fn by_code(code: &str) -> Option<u32> {")
    out.append("    if code.is_empty() {")
    out.append("        return None;")
    out.append("    }")
    out.append("    for (i, p) in PACKS.iter().enumerate() {")
    out.append("        if code.eq_ignore_ascii_case(p.code) {")
    out.append("            return Some(i as u32);")
    out.append("        }")
    out.append("    }")
    out.append("    if code.eq_ignore_ascii_case(\"zh\")")
    out.append("        || code.eq_ignore_ascii_case(\"zh-cn\")")
    out.append("        || code.eq_ignore_ascii_case(\"zh-hans\")")
    out.append("    {")
    out.append("        return Some(0);")
    out.append("    }")
    out.append("    if code.eq_ignore_ascii_case(\"en\")")
    out.append("        || code.eq_ignore_ascii_case(\"en-us\")")
    out.append("        || code.eq_ignore_ascii_case(\"en-gb\")")
    out.append("    {")
    out.append("        return Some(1);")
    out.append("    }")
    out.append("    if code.eq_ignore_ascii_case(\"ja\") || code.eq_ignore_ascii_case(\"ja-jp\") {")
    out.append("        return Some(2);")
    out.append("    }")
    out.append("    if code.eq_ignore_ascii_case(\"zh-tw\")")
    out.append("        || code.eq_ignore_ascii_case(\"zh-hant\")")
    out.append("        || code.eq_ignore_ascii_case(\"zh-hk\")")
    out.append("        || code.eq_ignore_ascii_case(\"zh-mo\")")
    out.append("    {")
    out.append("        return Some(3);")
    out.append("    }")
    out.append("    None")
    out.append("}")
    out.append("")
    return "\n".join(out)


def write(path, text, check):
    old = None
    if os.path.exists(path):
        with open(path, "r", encoding="utf-8") as fh:
            old = fh.read()
    if old == text:
        return True
    if check:
        print("langgen: stale: " + os.path.relpath(path, ROOT), file=sys.stderr)
        return False
    with open(path, "w", encoding="utf-8", newline="\n") as fh:
        fh.write(text)
    print("langgen: wrote " + os.path.relpath(path, ROOT))
    return True


def main():
    check = "--check" in sys.argv[1:]
    en_pairs = load_pairs()
    packs = load_packs(en_pairs)
    ok = write(OUT_C, gen_c(packs), check)
    ok = write(OUT_RS, gen_rs(packs), check) and ok
    if check and ok:
        counts = ", ".join("%s=%d" % (p["code"], len(p["pairs"])) for p in packs)
        print("langgen: packs are current (%s)" % counts)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
