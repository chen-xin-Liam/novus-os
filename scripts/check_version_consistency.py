#!/usr/bin/env python3
"""Verify acceptance-checklist section 1.4 (version consistency).

Items checked:
  0028  one VERSION drives kernel / distro / shell / installer versions
  0029  version appears in boot log, Settings-About, --version, image name,
        /etc/os-release
  0030  git tag v<VERSION> matches the release version
  0031  build timestamp and host are written into release metadata

Results are written to out/ci/version-consistency.json for evidence.
"""

from __future__ import annotations

import json
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))

from gen_version import (  # noqa: E402
    header_text,
    kernel_version,
    os_release_text,
    read_version,
    release_text,
)


def text_of(rel: str) -> str:
    path = ROOT / rel
    return path.read_text(encoding="utf-8") if path.exists() else ""


def git(*args: str) -> str:
    try:
        result = subprocess.run(
            ["git", *args], cwd=ROOT, capture_output=True, text=True, timeout=10
        )
    except (OSError, subprocess.SubprocessError):
        return ""
    return result.stdout.strip() if result.returncode == 0 else ""


def run_checks() -> tuple[bool, str]:
    v = read_version()
    version = v["NOVUS_VERSION"]
    checks: list[dict[str, object]] = []

    def check(name: str, ok: bool, detail: str) -> None:
        checks.append({"name": name, "ok": bool(ok), "detail": detail})

    kernel_h = text_of("kernel/kernel.h")
    build_rs = text_of("apps/build.rs")
    settings = text_of("apps/src/bin/settings.rs")
    setup = text_of("apps/src/bin/setup.rs")
    cmds = text_of("apps/src/shell/cmds.rs")
    kmain = text_of("kernel/kmain.c")
    boot = text_of("arch/x86_64/boot/main.c")
    tools_mk = text_of("tools/tools.mk")

    # 0028: a single source, consumed by every shipped component.
    check(
        "0028-generated-header",
        text_of("kernel/version.h") == header_text(v)
        and f"#define NOVUS_KERNEL_VERSION {kernel_version(version)}"
        in header_text(v),
        f"NOVUS_KERNEL_VERSION={kernel_version(version)}",
    )
    check(
        "0028-kernel-consumer",
        '#include "version.h"' in kernel_h and "NOVUS_KERNEL_VERSION" not in kernel_h,
        "kernel.h includes generated version.h",
    )
    check(
        "0028-rust-source",
        "cargo:rustc-env=NOVUS_VERSION=" in build_rs
        and "cargo:rerun-if-changed=../VERSION" in build_rs,
        "apps/build.rs reads root VERSION",
    )
    check(
        "0028-shell-and-settings",
        'env!("NOVUS_VERSION")' in cmds and 'env!("NOVUS_VERSION")' in settings,
        "nsh and Settings use env! version",
    )
    check(
        "0028-installer",
        'env!("NOVUS_VERSION")' in setup,
        "installer sidebar uses env! version",
    )
    stale = []
    for rel, pattern in (
        ("apps/src/bin/settings.rs", r'"0\.9"|Novus OS 0\.9'),
        ("kernel/kmain.c", r"rev 42"),
        ("arch/x86_64/boot/main.c", r"rev 42"),
    ):
        if re.search(pattern, text_of(rel)):
            stale.append(rel)
    check("0028-no-hardcoded-version", not stale, ", ".join(stale) or "none")

    # 0029: all five required locations.
    check(
        "0029-boot-log",
        "NOVUS_VERSION_STRING" in kmain and "NOVUS_VERSION_WSTRING" in boot,
        "boot stage and kernel log print the release version",
    )
    check(
        "0029-settings-about",
        "NOVUS_VERSION_NAME" in settings and "版本" in settings,
        "Settings About shows version and codename",
    )
    check(
        "0029-cli",
        '("--version", cmd_version)' in cmds and '("version", cmd_version)' in cmds,
        "nsh version / --version builtins",
    )
    check(
        "0029-image-name",
        "RELEASE_ISO     := out/novus-live-$(NOVUS_VERSION).iso" in tools_mk,
        "versioned distributive image name",
    )
    expected_os = os_release_text(v)
    built_os = text_of("out/os-release")
    check(
        "0029-os-release",
        f"VERSION_ID={version}" in expected_os
        and "--put out/os-release /etc/os-release" in tools_mk
        and (not built_os or built_os == expected_os),
        f"/etc/os-release VERSION_ID={version}"
        + (" (built artifact verified)" if built_os else " (build target verified)"),
    )

    # 0030: the release tag must be v<VERSION>.
    #
    # Two states are legitimate: the version is tagged (released), or it is
    # not tagged yet because it is still being prepared. What must never
    # happen is a tag for a *higher* version than VERSION: that means the
    # version was rolled back (or a tag was left behind when the number
    # changed), and the newest published release would silently disagree
    # with the tree. Tags for lower versions are just history - 0.0.1 stays
    # tagged while 0.0.2 is prepared.
    tag = git("tag", "-l", f"v{version}")

    def ver_tuple(text: str) -> tuple[int, int, int] | None:
        m = re.fullmatch(r"v(\d+)\.(\d+)\.(\d+)", text)
        return (int(m.group(1)), int(m.group(2)), int(m.group(3))) if m else None

    current = ver_tuple(f"v{version}")
    ahead = [
        t
        for t in git("tag", "-l", "v*").split()
        if (vt := ver_tuple(t)) is not None and current is not None and vt > current
    ]
    check(
        "0030-git-tag",
        (tag == f"v{version}" or tag == "") and not ahead,
        tag
        or (
            f"no tag v{version} yet (unreleased); tags newer than the tree: "
            + ", ".join(ahead)
            if ahead
            else f"no tag v{version} yet (unreleased)"
        ),
    )

    # 0031: release metadata carries build time, host and commit.
    expected_release = release_text(v)
    for key in ("BUILD_TIMESTAMP=", "BUILD_EPOCH=", "BUILD_HOST=", "BUILD_GIT_COMMIT="):
        check(f"0031-{key[:-1]}", key in expected_release, "generator emits " + key)
    built_release = text_of("out/RELEASE")
    if built_release:
        check(
            "0031-built-metadata",
            all(
                key in built_release
                for key in ("BUILD_TIMESTAMP=", "BUILD_HOST=", "BUILD_GIT_COMMIT=")
            ),
            "out/RELEASE present with build metadata",
        )

    ok = all(bool(item["ok"]) for item in checks)
    detail = f"{sum(bool(i['ok']) for i in checks)}/{len(checks)} version checks passed"
    out = ROOT / "out" / "ci"
    out.mkdir(parents=True, exist_ok=True)
    (out / "version-consistency.json").write_text(
        json.dumps(
            {"version": version, "ok": ok, "checks": checks},
            ensure_ascii=False,
            indent=2,
        )
        + "\n",
        encoding="utf-8",
    )
    return ok, detail


def main() -> int:
    ok, detail = run_checks()
    data = json.loads(
        (ROOT / "out" / "ci" / "version-consistency.json").read_text(encoding="utf-8")
    )
    for item in data["checks"]:
        print(f"[{'PASS' if item['ok'] else 'FAIL'}] {item['name']} - {item['detail']}")
    print(f"version-consistency: {detail}")
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
