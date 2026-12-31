#!/usr/bin/env python3
"""Build an unsigned x86_64 desktop candidate from the committed tree."""

from __future__ import annotations

import argparse
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

from gen_version import ROOT, read_version
from release_checksums import candidate_names, write_manifest
from release_inventory import write_inventory


def git(*args: str) -> str:
    return subprocess.check_output(["git", *args], cwd=ROOT, text=True).strip()


def build(jobs: int) -> Path:
    if git("status", "--porcelain", "--untracked-files=no"):
        raise ValueError("commit tracked changes before packaging HEAD")
    if not shutil.which("qemu-img"):
        raise ValueError("qemu-img is required for the desktop qcow2 image")
    commit = git("rev-parse", "HEAD")
    version = read_version()["NOVUS_VERSION"]
    tag = f"v{version}"
    tagged = tag in git("tag", "--points-at", commit).splitlines()
    if not tagged and git("tag", "--list", tag):
        raise ValueError(f"{tag} already names a different commit")
    parent = ROOT / "out" / "candidates"
    target = parent / f"novus-{version}-{commit[:12]}"
    if target.exists():
        raise ValueError(f"candidate already exists: {target}")
    parent.mkdir(parents=True, exist_ok=True)

    # Build in a local clone: no stale out/, ignored config or untracked files.
    # Stage on the same volume and expose the directory only after all outputs
    # and their manifest are complete. Nothing here creates a tag or uploads.
    with tempfile.TemporaryDirectory(prefix=".candidate-", dir=parent) as work:
        source = Path(work) / "src"
        bundle = Path(work) / "dist"
        bundle.mkdir()
        subprocess.run(["git", "clone", "--quiet", "--local", "--no-checkout",
                        str(ROOT), str(source)], check=True)
        subprocess.run(["git", "checkout", "--quiet", "--detach", commit],
                       cwd=source, check=True)
        env = os.environ.copy()
        for key in tuple(env):
            if key.startswith(("CONFIG_NOVUS_", "ENABLE_")) or key in (
                "MAKEFLAGS", "MFLAGS", "MAKEOVERRIDES", "GNUMAKEFLAGS", "MAKEFILES",
                "MAKELEVEL", "NKM_SEED", "CARGO_TARGET_DIR", "RUSTFLAGS",
                "SYS_SIZE_MB", "DISK_SIZE_MB", "ESP_SIZE_MB", "ESP_TPL_SIZE_MB",
            ):
                del env[key]
        env["NOVUS_BUILD_REVISION"] = commit
        subprocess.run(["make", f"-j{jobs}", "ARCH=x86_64", "SERVER=0", "DEBUG=0",
                        "E2E=0", "HDA=0", "iso", "disk-img"],
                       cwd=source, env=env, check=True)

        out = source / "out"
        iso = f"novus-live-{version}.iso"
        disk = f"novus-desktop-{version}.img"
        vm = f"novus-desktop-{version}.qcow2"
        archive = f"novus-source-{version}.tar.gz"
        # The Live ISO includes setup. novus-install.iso is an unattended
        # installer test fixture and must not be distributed to end users.
        for name in (iso, disk):
            (out / name).rename(bundle / name)
        subprocess.run(["qemu-img", "convert", "-f", "raw", "-O", "qcow2",
                        str(bundle / disk), str(bundle / vm)], check=True)
        subprocess.run(["git", "archive", "--format=tar.gz",
                        f"--prefix=novus-{version}/", "-o", str(bundle / archive),
                        commit], cwd=source, check=True)

        # Do not export the builder's hostname or its local paths.
        metadata = dict(line.split("=", 1) for line in
                        (out / "RELEASE").read_text(encoding="utf-8").splitlines())
        if metadata["NOVUS_VERSION"] != version or metadata["BUILD_GIT_COMMIT"] != commit:
            raise ValueError("build metadata and candidate revision disagree")
        release = (f"NOVUS_VERSION={version}\nBUILD_GIT_COMMIT={commit}\n"
                   f"BUILD_GIT_TAG={tag if tagged else 'none'}\n"
                   f"BUILD_TIMESTAMP={metadata['BUILD_TIMESTAMP']}\n"
                   "ARCH=x86_64\nEDITION=desktop\nSTATUS=unsigned-candidate\n")
        (bundle / "RELEASE").write_bytes(release.encode("utf-8"))
        docs = {name: name for name in ("deps.lock", "LICENSE", "COPYING",
                                        "DRIVER-LICENSE.md", "TERMS.md", "CHANGELOG.md")}
        docs.update({"novus_defconfig": "configs/novus_defconfig",
                     "THIRD-PARTY.md": "third_party/README.md",
                     "LICENSE.nuomi": "third_party/nuomi_pl/LICENSE",
                     "KNOWN-ISSUES.md": "docs/已知问题.md",
                     "components.json": "out/components.json"})
        for name, path in docs.items():
            shutil.copyfile(source / path, bundle / name)
        write_inventory(source, bundle, version, commit)
        write_manifest(bundle, candidate_names(version))
        bundle.rename(target)
    return target


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("-j", "--jobs", type=int, default=4)
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error("jobs must be positive")
    try:
        target = build(args.jobs)
    except (OSError, ValueError, KeyError, subprocess.CalledProcessError) as error:
        print(f"release-candidate: {error}", file=sys.stderr)
        return 1
    print(f"Unsigned candidate: {target}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
