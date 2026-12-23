#!/usr/bin/env python3
"""Generate the C and Rust component version tables and Terms text.

The root components.toml is the single source of truth for per-component
versions, enabled flags and custom content; assets/terms.toml is the source
for the bilingual in-product Terms of Use. VERSION remains the OS release
version and must match [release].os_version.

Modes:
  default              write kernel/components.h, kernel/components.c,
                       apps/src/components.rs, apps/src/terms_text.rs
  --check              byte-compare the generated files (CI drift gate)
  --print KEY          print a release value or a component field
                       (component.<id>.version / .enabled / .custom)
  --release DIR        write DIR/components.json (machine-readable manifest)
"""

from __future__ import annotations

import json
import re
import sys
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
COMPONENTS_TOML = ROOT / "components.toml"
TERMS_TOML = ROOT / "assets" / "terms.toml"
VERSION_FILE = ROOT / "VERSION"

HEADER = ROOT / "kernel" / "components.h"
SOURCE = ROOT / "kernel" / "components.c"
RUST_COMPONENTS = ROOT / "apps" / "src" / "components.rs"
RUST_TERMS = ROOT / "apps" / "src" / "terms_text.rs"

SEMVER = re.compile(r"^\d+\.\d+\.\d+$")
ID_RE = re.compile(r"^[a-z][a-z0-9-]*$")
MAX_CUSTOM = 128
MAX_CLAUSE_BYTES = 90


def read_version() -> dict[str, str]:
    values: dict[str, str] = {}
    for line in VERSION_FILE.read_text(encoding="utf-8").splitlines():
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        if "=" not in line:
            raise SystemExit(f"VERSION: malformed line {line!r}")
        key, value = line.split("=", 1)
        values[key.strip()] = value.strip().strip('"')
    for key in ("NOVUS_VERSION", "NOVUS_VERSION_NAME"):
        if key not in values:
            raise SystemExit(f"VERSION: missing {key}")
    return values


def cstr(s: str) -> str:
    return json.dumps(s, ensure_ascii=False)


def load() -> dict[str, object]:
    version = read_version()
    comp = tomllib.loads(COMPONENTS_TOML.read_text(encoding="utf-8"))
    terms = tomllib.loads(TERMS_TOML.read_text(encoding="utf-8"))

    release = comp.get("release", {})
    os_version = release.get("os_version")
    terms_version = release.get("terms_version")
    if os_version != version["NOVUS_VERSION"]:
        raise SystemExit(
            f"components.toml: release.os_version={os_version!r} does not "
            f"match VERSION NOVUS_VERSION={version['NOVUS_VERSION']!r}")
    if not isinstance(terms_version, str) or not SEMVER.fullmatch(terms_version):
        raise SystemExit("components.toml: release.terms_version must be semver")
    if terms.get("version") != terms_version:
        raise SystemExit(
            f"assets/terms.toml: version={terms.get('version')!r} does not "
            f"match components.toml release.terms_version={terms_version!r}")

    components = comp.get("component", [])
    if not isinstance(components, list) or not components:
        raise SystemExit("components.toml: at least one [[component]] is required")
    seen: set[str] = set()
    for c in components:
        cid = c.get("id")
        if not isinstance(cid, str) or not ID_RE.fullmatch(cid):
            raise SystemExit(f"components.toml: bad component id {cid!r}")
        if cid in seen:
            raise SystemExit(f"components.toml: duplicate component id {cid!r}")
        seen.add(cid)
        if c.get("kind") not in ("c", "rust"):
            raise SystemExit(f"components.toml: {cid}: kind must be 'c' or 'rust'")
        if not isinstance(c.get("version"), str) or not SEMVER.fullmatch(c["version"]):
            raise SystemExit(f"components.toml: {cid}: version must be semver")
        if not isinstance(c.get("enabled"), bool):
            raise SystemExit(f"components.toml: {cid}: enabled must be bool")
        if not isinstance(c.get("custom"), str):
            raise SystemExit(f"components.toml: {cid}: custom must be a string")
        if len(c["custom"].encode("utf-8")) > MAX_CUSTOM:
            raise SystemExit(f"components.toml: {cid}: custom exceeds {MAX_CUSTOM} bytes")
        path = c.get("path")
        if not isinstance(path, str) or not (ROOT / path).exists():
            raise SystemExit(f"components.toml: {cid}: path {path!r} does not exist")
        # The C identifier is derived from the id so the generated header and
        # Rust constant names stay in sync.
        c["symbol"] = cid.upper().replace("-", "_")

    clauses = terms.get("clause", [])
    if not isinstance(clauses, list) or not clauses:
        raise SystemExit("assets/terms.toml: at least one [[clause]] is required")
    for i, cl in enumerate(clauses):
        for lang in ("zh", "en"):
            text = cl.get(lang)
            if not isinstance(text, str) or not text.strip():
                raise SystemExit(f"assets/terms.toml: clause {i}: missing {lang}")
            if len(text.encode("utf-8")) > MAX_CLAUSE_BYTES:
                raise SystemExit(
                    f"assets/terms.toml: clause {i} {lang} exceeds "
                    f"{MAX_CLAUSE_BYTES} bytes")

    return {
        "version": version,
        "os_version": os_version,
        "terms_version": terms_version,
        "terms_effective": terms.get("effective", ""),
        "components": components,
        "clauses": clauses,
    }


def header_text(d: dict[str, object]) -> str:
    comps = d["components"]
    out = [
        "/* Generated from components.toml by scripts/gen_components.py - do not edit. */",
        "#ifndef NOVUS_COMPONENTS_H",
        "#define NOVUS_COMPONENTS_H",
        "",
        "#include \"uefi.h\"",
        "",
        f"#define NOVUS_COMPONENT_COUNT {len(comps)}u",
        f"#define NOVUS_COMPONENT_TERMS_VERSION \"{d['terms_version']}\"",
        "",
        "typedef struct {",
        "  const char *id;",
        "  const char *kind;",
        "  const char *version;",
        "  const char *custom;",
        "  UINT8       enabled;",
        "} novus_component_t;",
        "",
        "extern const novus_component_t g_novus_components[NOVUS_COMPONENT_COUNT];",
        "",
    ]
    for idx, c in enumerate(comps):  # type: ignore[union-attr]
        sym = c["symbol"]
        out += [
            f"#define NOVUS_COMP_{sym}_INDEX {idx}u",
            f"#define NOVUS_COMP_{sym}_VERSION \"{c['version']}\"",
            f"#define NOVUS_COMP_{sym}_ENABLED {1 if c['enabled'] else 0}u",
            f"#define NOVUS_COMP_{sym}_CUSTOM {cstr(c['custom'])}",
        ]
    out += ["", "#endif /* NOVUS_COMPONENTS_H */", ""]
    return "\n".join(out)


def source_text(d: dict[str, object]) -> str:
    out = [
        "/* Generated from components.toml by scripts/gen_components.py - do not edit. */",
        "#include \"components.h\"",
        "",
        "const novus_component_t g_novus_components[NOVUS_COMPONENT_COUNT] = {",
    ]
    for c in d["components"]:  # type: ignore[union-attr]
        out.append(
            f"  {{{cstr(c['id'])}, {cstr(c['kind'])}, {cstr(c['version'])}, "
            f"{cstr(c['custom'])}, {1 if c['enabled'] else 0}u}},")
    out += ["};", ""]
    return "\n".join(out)


def rust_components_text(d: dict[str, object]) -> str:
    out = [
        "// Generated from components.toml by scripts/gen_components.py - do not edit.",
        "",
        "#[derive(Clone, Copy)]",
        "pub struct Component {",
        "    pub id: &'static str,",
        "    pub kind: &'static str,",
        "    pub version: &'static str,",
        "    pub custom: &'static str,",
        "    pub enabled: bool,",
        "}",
        "",
        "pub const OS_VERSION: &str = " + cstr(d["os_version"]) + ";",
        "pub const TERMS_VERSION: &str = " + cstr(d["terms_version"]) + ";",
        "pub const TERMS_EFFECTIVE: &str = " + cstr(d["terms_effective"]) + ";",
        "",
        "pub const COMPONENTS: &[Component] = &[",
    ]
    for c in d["components"]:  # type: ignore[union-attr]
        out.append(
            "    Component { id: " + cstr(c["id"]) +
            ", kind: " + cstr(c["kind"]) +
            ", version: " + cstr(c["version"]) +
            ", custom: " + cstr(c["custom"]) +
            ", enabled: " + ("true" if c["enabled"] else "false") + " },")
    out += [
        "];",
        "",
        "pub fn version(id: &str) -> Option<&'static str> {",
        "    COMPONENTS.iter().find(|c| c.id == id).map(|c| c.version)",
        "}",
        "",
        "pub fn custom(id: &str) -> Option<&'static str> {",
        "    COMPONENTS.iter().find(|c| c.id == id).map(|c| c.custom)",
        "}",
        "",
        "pub fn enabled(id: &str) -> bool {",
        "    COMPONENTS.iter().any(|c| c.id == id && c.enabled)",
        "}",
        "",
    ]
    return "\n".join(out)


def rust_terms_text(d: dict[str, object]) -> str:
    clauses = d["clauses"]
    out = [
        "// Generated from assets/terms.toml by scripts/gen_components.py - do not edit.",
        "",
        "pub const TERMS_VERSION: &str = " + cstr(d["terms_version"]) + ";",
        "pub const TERMS_EFFECTIVE: &str = " + cstr(d["terms_effective"]) + ";",
        "",
        "pub const TERMS_ZH: &[&str] = &[",
    ]
    for cl in clauses:  # type: ignore[union-attr]
        out.append("    " + cstr(cl["zh"]) + ",")
    out += ["];", "", "pub const TERMS_EN: &[&str] = &["]
    for cl in clauses:  # type: ignore[union-attr]
        out.append("    " + cstr(cl["en"]) + ",")
    out += [
        "];",
        "",
        "pub const TERMS_COUNT: usize = TERMS_ZH.len();",
        "",
        "pub fn lines(lang: u32) -> &'static [&'static str] {",
        "    if lang == 1 { TERMS_EN } else { TERMS_ZH }",
        "}",
        "",
    ]
    return "\n".join(out)


def manifest_json(d: dict[str, object]) -> str:
    return json.dumps({
        "os_version": d["os_version"],
        "terms_version": d["terms_version"],
        "terms_effective": d["terms_effective"],
        "components": [
            {k: c[k] for k in ("id", "kind", "path", "version", "enabled", "custom")}
            for c in d["components"]  # type: ignore[union-attr]
        ],
        "terms": d["clauses"],
    }, ensure_ascii=False, indent=2) + "\n"


def main() -> int:
    d = load()
    targets = {
        HEADER: header_text(d),
        SOURCE: source_text(d),
        RUST_COMPONENTS: rust_components_text(d),
        RUST_TERMS: rust_terms_text(d),
    }

    args = sys.argv[1:]
    if args and args[0] == "--check":
        stale = [str(p.relative_to(ROOT)) for p, text in targets.items()
                 if not p.exists() or p.read_text(encoding="utf-8") != text]
        if stale:
            for name in stale:
                print(f"stale: {name} does not match components.toml; "
                      "run python3 scripts/gen_components.py")
            return 1
        print("gen_components: generated files are current")
        return 0

    if args and args[0] == "--print":
        if len(args) != 2:
            raise SystemExit("usage: gen_components.py --print KEY")
        key = args[1]
        if key in ("NOVUS_VERSION", "NOVUS_VERSION_NAME"):
            print(d["version"][key])  # type: ignore[index]
            return 0
        if key == "TERMS_VERSION":
            print(d["terms_version"])
            return 0
        m = re.fullmatch(r"component\.([a-z0-9-]+)\.(version|enabled|custom)", key)
        if m:
            for c in d["components"]:  # type: ignore[union-attr]
                if c["id"] == m.group(1):
                    val = c[m.group(2)]
                    print("true" if val is True else "false" if val is False else val)
                    return 0
        raise SystemExit(f"gen_components.py: unknown key {key!r}")

    if args and args[0] == "--release":
        if len(args) != 2:
            raise SystemExit("usage: gen_components.py --release DIR")
        dest = Path(args[1]) / "components.json"
        dest.parent.mkdir(parents=True, exist_ok=True)
        dest.write_text(manifest_json(d), encoding="utf-8")
        print(f"gen_components: wrote {dest}")
        return 0

    if args:
        raise SystemExit(f"gen_components.py: unknown option {args[0]!r}")

    for path, text in targets.items():
        path.write_text(text, encoding="utf-8")
    print("gen_components: wrote C and Rust component tables and Terms text")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
