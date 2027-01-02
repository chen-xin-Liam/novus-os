#!/usr/bin/env python3
"""Verify the component version manifest and bilingual Terms of Use wiring.

Checks that:
  - components.toml and assets/terms.toml agree with VERSION and with each
    other, and every generated C/Rust table is current;
  - the kernel C side consumes the generated table, terms state, sysinfo
    requests and the installer propagation;
  - the Rust apps consume the generated component/terms modules, expose the
    terms in both installer (setup) and first-boot wizard (oobe), and gate
    progression on acceptance;
  - the bilingual legal docs (TERMS.md / docs/en/TERMS.md) exist and carry
    the current terms version.

Results are written to out/ci/components-abi.json for evidence.
"""

from __future__ import annotations

import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))

from gen_components import (  # noqa: E402
    HEADER, RUST_COMPONENTS, RUST_TERMS, SOURCE,
    header_text, load, rust_components_text, rust_terms_text, source_text,
)

OUT = ROOT / "out" / "ci" / "components-abi.json"


def text_of(rel: str) -> str:
    path = ROOT / rel
    return path.read_text(encoding="utf-8") if path.exists() else ""


def run_checks() -> tuple[bool, str]:
    checks: list[dict[str, object]] = []

    def check(name: str, ok: bool, detail: str) -> None:
        checks.append({"name": name, "ok": bool(ok), "detail": detail})

    def has(pattern: str, text: str, flags: int = 0) -> bool:
        return re.search(pattern, text, flags) is not None

    d = load()
    terms_version = d["terms_version"]
    comps = d["components"]
    clauses = d["clauses"]

    # Manifest and generators.
    check("release-matches-VERSION",
          d["os_version"] == d["version"]["NOVUS_VERSION"],
          "components.toml release.os_version equals root VERSION")
    for path, expected, label in (
        (HEADER, header_text(d), "kernel/components.h"),
        (SOURCE, source_text(d), "kernel/components.c"),
        (RUST_COMPONENTS, rust_components_text(d), "apps/src/components.rs"),
        (RUST_TERMS, rust_terms_text(d), "apps/src/terms_text.rs"),
    ):
        check(f"generated-{label}", path.exists() and
              path.read_text(encoding="utf-8") == expected,
              f"{label} matches components.toml / assets/terms.toml")
    check("drift-gate-wired",
          "scripts/gen_components.py" in text_of("scripts/ci_common.py"),
          "gen_components.py --check is part of generated-drift")
    check("terms-zh-en-parity",
          len(clauses) >= 6 and all(c["zh"] and c["en"] for c in clauses),
          f"{len(clauses)} bilingual terms clauses present")

    # C kernel consumption.
    kernel_h = text_of("kernel/kernel.h")
    kmain = text_of("kernel/kmain.c")
    sysinfo_h = text_of("kernel/sysinfo.h")
    sysinfo_c = text_of("kernel/sysinfo.c")
    session_c = text_of("kernel/session.c")
    install_c = text_of("kernel/install.c")
    trap_c = text_of("kernel/trap.c")
    makefile = text_of("Makefile")
    paths_h = text_of("kernel/nvus_paths.h")
    check("c-table-in-build",
          "kernel/components.c" in makefile and "kernel/terms.c" in makefile,
          "generated components.c and terms.c are in Makefile SRC")
    check("c-header-included",
          '#include "components.h"' in kernel_h,
          "kernel.h includes the generated components.h")
    check("c-terms-init",
          "terms_init();" in kmain and "terms.h" in kmain,
          "kmain calls terms_init()")
    check("c-terms-sysinfo",
          "#define SYSINFO_REQ_TERMS" in sysinfo_h and
          "#define SYSINFO_REQ_COMPONENT" in sysinfo_h and
          "req_terms(m);" in sysinfo_c and "req_component(m);" in sysinfo_c,
          "sysinfo exposes terms acceptance and component queries")
    check("c-session-gate",
          "if (!terms_accepted())" in session_c and "return -35;" in session_c,
          "SESSION_OP_SETUP refuses account creation before terms acceptance")
    check("c-installer-propagation",
          "install_set_terms_accepted" in trap_c and
          "write_terms(&fs)" in install_c and
          "NVUS_TERMS_FILE" in paths_h,
          "installer writes terms acceptance into the new system")
    check("c-component-count",
          "NOVUS_COMPONENT_COUNT" in sysinfo_c and
          f"#define NOVUS_COMPONENT_COUNT {len(comps)}u" in header_text(d),
          "generated component count is consumed by sysinfo")

    # Rust app consumption.
    lib_rs = text_of("apps/src/lib.rs")
    build_rs = text_of("apps/build.rs")
    sinfo_rs = text_of("apps/src/sinfo.rs")
    install_rs = text_of("apps/src/install.rs")
    oobe_rs = text_of("apps/src/bin/oobe/main.rs")
    setup_rs = text_of("apps/src/bin/setup/main.rs")
    check("rust-modules",
          "pub mod components;" in lib_rs and "pub mod terms_text;" in lib_rs,
          "apps/src/lib.rs exposes generated modules")
    check("rust-rerun",
          "cargo:rerun-if-changed=../components.toml" in build_rs and
          "cargo:rerun-if-changed=../assets/terms.toml" in build_rs,
          "apps/build.rs rebuilds on manifest or terms change")
    check("rust-sinfo-wired",
          "pub const REQ_TERMS" in sinfo_rs and
          "pub fn accept_terms" in sinfo_rs and
          "pub fn component" in sinfo_rs,
          "sinfo exposes terms and component queries")
    check("rust-install-wired",
          "pub const OP_TERMS" in install_rs and
          "pub fn set_terms_accepted" in install_rs,
          "install client propagates terms acceptance")
    check("rust-oobe-terms",
          "terms_text::lines" in oobe_rs and
          "sinfo::accept_terms" in oobe_rs and
          "st.terms_accepted" in oobe_rs and
          "(\"使用条款\", \"Terms of Use\")" in oobe_rs,
          "OOBE shows bilingual terms and gates account creation on acceptance")
    check("rust-setup-terms",
          "terms_text::lines" in setup_rs and
          "install::set_terms_accepted" in setup_rs and
          "app.terms_scroll" in setup_rs,
          "installer shows bilingual terms and propagates acceptance")

    # Legal docs.
    terms_zh = text_of("TERMS.md")
    terms_en = text_of("docs/en/TERMS.md")
    check("legal-zh-doc", terms_version in terms_zh and "GPLv2" in terms_zh
          and "docs/en/TERMS.md" in terms_zh,
          "TERMS.md carries the current terms version and English link")
    check("legal-en-doc", terms_version in terms_en and "GPLv2" in terms_en
          and "../../TERMS.md" in terms_en,
          "docs/en/TERMS.md carries the current terms version and Chinese link")
    check("legal-index", "TERMS.md" in text_of("docs/en/INDEX.md"),
          "English docs index lists TERMS.md")

    passed = sum(1 for c in checks if c["ok"])
    result = {
        "section": "component version control and bilingual Terms of Use",
        "terms_version": terms_version,
        "component_count": len(comps),
        "clause_count": len(clauses),
        "passed": passed,
        "total": len(checks),
        "checks": checks,
    }
    OUT.parent.mkdir(parents=True, exist_ok=True)
    OUT.write_text(json.dumps(result, indent=2, ensure_ascii=False) + "\n",
                   encoding="utf-8")
    print(f"check-components: {passed}/{len(checks)} checks passed; evidence {OUT}")
    return passed == len(checks), f"{passed}/{len(checks)} checks passed"


def main() -> int:
    ok, _ = run_checks()
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
