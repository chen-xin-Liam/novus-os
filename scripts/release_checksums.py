#!/usr/bin/env python3
"""Write or verify SHA256SUMS for Novus release artifacts."""

from __future__ import annotations

import argparse
import hashlib
import io
import os
import re
import subprocess
import sys
from pathlib import Path
from tempfile import NamedTemporaryFile, TemporaryDirectory

from gen_version import ROOT, read_version

# Only simple, portable basenames are shipped. Keep verification independent
# of the checkout version so older downloads can still be verified.
ROW = re.compile(r"([0-9a-f]{64})  ([A-Za-z0-9][A-Za-z0-9_.-]*)")


def artifacts(version: str) -> list[str]:
    return [
        "novus-live.iso", f"novus-live-{version}.iso",
        "novus-desktop.img", f"novus-desktop-{version}.img",
        f"novus-desktop-{version}.qcow2", f"novus-source-{version}.tar.gz",
        "novus.img", "esp-tpl.img", "NOVUS.EFI", "RELEASE",
        "novus_defconfig", "deps.lock", "LICENSE", "COPYING", "CHANGELOG.md",
        "SBOM.json", "components.json", "THIRD-PARTY.md", "LICENSE.nuomi",
        "DRIVER-LICENSE.md", "TERMS.md", "KNOWN-ISSUES.md",
    ]


def digest(path: Path, *, allow_empty: bool = False) -> str:
    if path.is_symlink() or not path.is_file() or (not allow_empty and path.stat().st_size == 0):
        raise ValueError(f"not a non-empty regular file: {path.name}")
    sha = hashlib.sha256()
    with path.open("rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            sha.update(chunk)
    return sha.hexdigest()


def write_manifest(directory: Path, names: list[str]) -> None:
    if not names:
        raise ValueError(f"nothing to checksum in {directory}")
    rows = [f"{digest(directory / name)}  {name}\n" for name in sorted(names)]
    # A failed read/write must leave any previous manifest intact.
    with NamedTemporaryFile(dir=directory, delete=False) as handle:
        temp = Path(handle.name)
    try:
        temp.write_bytes("".join(rows).encode("ascii"))
        temp.chmod(0o644)
        temp.replace(directory / "SHA256SUMS")
    finally:
        temp.unlink(missing_ok=True)
    print(f"{len(rows)} file(s) -> {directory / 'SHA256SUMS'}")


def read_manifest(directory: Path) -> bytes:
    manifest = directory / "SHA256SUMS"
    if manifest.is_symlink() or not manifest.is_file():
        raise ValueError(f"no regular manifest at {manifest}")
    if manifest.stat().st_size > 1 << 20:
        raise ValueError("manifest exceeds 1 MiB")
    return manifest.read_bytes()


def verify(directory: Path, data: bytes, *, complete: bool = False) -> bool:
    seen = set()
    failed = 0
    with io.StringIO(data.decode("ascii"), newline=None) as handle:
        for lineno, line in enumerate(handle, 1):
            match = ROW.fullmatch(line.rstrip("\n"))
            if not match or match[2] in seen or match[2] in ("SHA256SUMS", "SHA256SUMS.asc"):
                print(f"INVALID  SHA256SUMS:{lineno}", file=sys.stderr)
                failed += 1
                continue
            expected, name = match.groups()
            seen.add(name)
            try:
                actual = digest(directory / name)
            except (ValueError, OSError) as error:
                print(f"FAILED   {name}: {error}", file=sys.stderr)
                failed += 1
                continue
            if actual != expected:
                print(f"FAILED   {name}", file=sys.stderr)
                failed += 1
            else:
                print(f"OK       {name}")
    if not seen:
        print("INVALID  empty manifest", file=sys.stderr)
        return False
    if complete:
        version = read_version()["NOVUS_VERSION"]
        expected = set(candidate_names(version))
        actual = {p.name for p in directory.iterdir()} - {"SHA256SUMS"}
        if expected != seen or actual != seen:
            raise ValueError("sign only a complete candidate with no extra files")
    print(f"{len(seen)} checked, {failed} failed")
    return failed == 0


def candidate_names(version: str) -> list[str]:
    # Exclude the unversioned developer images and individual boot components.
    return [name for name in artifacts(version) if name not in
            ("novus-live.iso", "novus-desktop.img", "novus.img", "esp-tpl.img", "NOVUS.EFI")]


def signed_manifest(directory: Path, fingerprint: str, *, sign: bool) -> bool:
    """Use an explicit, independently obtained release fingerprint, never a default key."""
    if not re.fullmatch(r"[0-9A-Fa-f]{40}(?:[0-9A-Fa-f]{24})?", fingerprint):
        raise ValueError("supply the full release fingerprint without spaces")
    gpg = ["gpg", "--no-options", "--batch", "--no-auto-key-retrieve", "--no-auto-key-locate"]
    signature = directory.resolve() / "SHA256SUMS.asc"
    data = read_manifest(directory)

    def authenticate(path: Path) -> None:
        if path.is_symlink() or not path.is_file():
            raise ValueError("missing detached signature")
        subprocess.run([*gpg, "--assert-signer", fingerprint, "--verify", str(path), "-"],
                       input=data, check=True)

    if not sign:
        authenticate(signature)
        return verify(directory, data)

    if not verify(directory, data, complete=True):
        return False
    # Explicit maintainer action only. Use the existing local GnuPG agent.
    # Sign exactly the bytes checked above, re-verify before publishing, and
    # never replace an existing signature (even if another process won).
    with TemporaryDirectory(dir=directory) as scratch:
        temp = Path(scratch).resolve() / signature.name
        subprocess.run([*gpg, "--local-user", fingerprint, "--armor", "--detach-sign",
                        "--output", str(temp), "-"], input=data, check=True)
        authenticate(temp)
        if read_manifest(directory) != data:
            raise ValueError("manifest changed while signing")
        os.link(temp, signature)
    print(f"Detached signature: {signature}")
    return True


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--check", action="store_true", help="verify an existing manifest")
    mode.add_argument("--sign", metavar="FINGERPRINT", help="sign a complete candidate explicitly")
    mode.add_argument("--verify-signed", metavar="FINGERPRINT", help="require signer and file hashes")
    parser.add_argument("directory", nargs="?", type=Path, default=ROOT / "out")
    args = parser.parse_args()
    directory = args.directory
    try:
        if args.sign is not None or args.verify_signed is not None:
            sign = args.sign is not None
            valid = signed_manifest(directory, args.sign if sign else args.verify_signed, sign=sign)
            return 0 if valid else 1
        if args.check:
            return 0 if verify(directory, read_manifest(directory)) else 1
        signature = directory / "SHA256SUMS.asc"
        if signature.exists() or signature.is_symlink():
            raise ValueError("refusing to replace a signed manifest")
        # A development build may legitimately only have produced the ISO.
        # Never use a glob here: out/ may also contain test disks or old ISOs.
        names = []
        for name in artifacts(read_version()["NOVUS_VERSION"]):
            if (directory / name).exists():
                names.append(name)
            else:
                print(f"release-checksums: skip {name} (not built)", file=sys.stderr)
        write_manifest(directory, names)
        return 0
    except subprocess.CalledProcessError as error:
        print(f"release-checksums: GnuPG failed ({error.returncode})", file=sys.stderr)
        return 1
    except (OSError, ValueError) as error:
        print(f"release-checksums: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
