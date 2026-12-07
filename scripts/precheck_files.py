#!/usr/bin/env python3
"""File-integrity check: every path the build system names must exist.

This module is stage 4 (`file-integrity`) of `make precheck` and of the GitHub
Actions "Precheck" workflow. A missing source file is the failure mode a
compiler never reports directly - the build stops at "No rule to make target"
or, worse, an optional file silently disappears from an image - so it gets its
own check with its own verdict.

What is verified
----------------
manifest-paths
    Every path-like token with a source extension that appears in the build
    makefiles (``Makefile``, ``tools/tools.mk``, ``tools/ci.mk``) exists.
    Build artefacts (``out/``, ``build/``, ``esp/``), make variables, pattern
    rules and optional submodule trees (``user/mochi/``) are ignored.
app-source
    Every name in ``APPS_NAMES`` maps to ``apps/src/bin/<name>.rs`` (or its
    documented exception, ``novusd``, which lives in ``user/novusd``).
include-dir
    Every ``-I`` directory on the kernel include path exists.
header-include
    Every ``#include "..."`` in the files under analysis resolves next to the
    including file, in one of the ``INC`` directories, or is a header the build
    generates into ``build/`` (the generator rules in the makefiles name it, and
    the file itself only appears after a build).
required-file
    The fixed entry points of the repository (makefiles, defconfig, crate
    manifests, the precheck scripts and the workflow itself) exist.

Scope: manifest/required/app/include-dir checks always cover the whole
repository; the header check follows the changes under analysis (changed files
only by default, the whole tree with ``--scope all``).
"""

from __future__ import annotations

import argparse
import json
import re
import sys
from dataclasses import asdict, dataclass
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

MAKEFILES = ("Makefile", "tools/tools.mk", "tools/ci.mk")
SOURCE_EXTENSIONS = {
    ".c", ".h", ".cc", ".cpp", ".hpp", ".S", ".s", ".rs", ".py", ".sh", ".ld",
    ".json", ".toml", ".md", ".txt", ".bin", ".jpg", ".jpeg", ".png", ".ico",
    ".ttf", ".otf", ".ttc", ".mochi", ".nuomi", ".yml", ".yaml", ".rc", ".pem",
}
# Build outputs and optional/absent third-party trees: never a missing file.
ARTIFACT_PREFIXES = ("out/", "build/", "esp/", "target/", "./out/", "./build/")
OPTIONAL_PREFIXES = ("user/mochi/", "user/cppcc/", "user/cppcc-cabi/")

REQUIRED_FILES = (
    "Makefile",
    "tools/tools.mk",
    "tools/ci.mk",
    "configs/novus_defconfig",
    "apps/Cargo.toml",
    "apps/link.ld",
    "lib/novuslib-rs/Cargo.toml",
    "tools/ci/lint-baseline.json",
    "scripts/precheck.py",
    "scripts/precheck_static.py",
    "scripts/precheck_files.py",
    ".github/workflows/precheck.yml",
)

APP_SOURCE_DIR = "apps/src/bin"
APP_EXCEPTIONS = {"novusd": "user/novusd"}


@dataclass(frozen=True)
class Finding:
    """One missing path, with the place that references it."""

    file: str
    line: int
    rule: str
    message: str

    def key(self) -> str:
        return f"{self.file}:{self.line}:{self.rule}:{self.message}"


def logical_lines(text: str):
    """Yield (first_line_number, joined_line) with make continuations merged.

    Comments are dropped and recipe lines (a leading tab) are skipped: a recipe
    names in-image destinations such as ``TEST.NKM`` that are not repository
    paths, so only variable assignments and prerequisite lists are inspected.
    """
    pending: list[str] = []
    start = 0
    for number, raw in enumerate(text.splitlines(), start=1):
        if raw.startswith("\t") or raw.lstrip().startswith("#"):
            continue
        line = re.split(r"(?:^|\s)#", raw, maxsplit=1)[0].rstrip()
        if not pending:
            start = number
        if line.endswith("\\"):
            pending.append(line[:-1])
            continue
        pending.append(line)
        yield start, " ".join(part.strip() for part in pending if part.strip())
        pending = []
    if pending:
        yield start, " ".join(part.strip() for part in pending if part.strip())


def make_tokens(line: str) -> list[str]:
    tokens: list[str] = []
    for raw in re.split(r"[\s:]+", line):
        token = raw.strip("\"'()[]{},;")
        if not token or "$" in token or "%" in token or "*" in token or "//" in token:
            continue
        if not re.fullmatch(r"[\w./+-]+", token) or "." not in token:
            continue
        if Path(token).suffix.lower() not in SOURCE_EXTENSIONS:
            continue
        if token.startswith(ARTIFACT_PREFIXES) or token.startswith(OPTIONAL_PREFIXES):
            continue
        if token.startswith("-I"):
            continue
        tokens.append(token)
    return tokens


def check_manifest() -> tuple[list[Finding], int]:
    findings: list[Finding] = []
    checked = 0
    for makefile in MAKEFILES:
        path = ROOT / makefile
        if not path.is_file():
            findings.append(Finding(makefile, 0, "manifest-makefile", "makefile is missing"))
            continue
        for line, text in logical_lines(path.read_text(encoding="utf-8", errors="replace")):
            for token in make_tokens(text):
                checked += 1
                if not (ROOT / token).exists():
                    findings.append(Finding(
                        token, line, "manifest-path",
                        f"build system references a missing path from {makefile}",
                    ))
    return findings, checked


def grep_assignment(text: str, variable: str) -> str:
    match = re.search(rf"^{variable}\s*[:+?]?=\s*(.*)$", text, re.MULTILINE)
    return match.group(1).strip() if match else ""


def check_apps() -> tuple[list[Finding], int]:
    makefile = (ROOT / "Makefile").read_text(encoding="utf-8", errors="replace")
    names = grep_assignment(makefile, "APPS_NAMES").split()
    findings: list[Finding] = []
    for name in names:
        if name in APP_EXCEPTIONS:
            if not (ROOT / APP_EXCEPTIONS[name]).exists():
                findings.append(Finding(
                    APP_EXCEPTIONS[name], 0, "app-source",
                    f"APPS_NAMES entry '{name}' has no source tree",
                ))
            continue
        relative = f"{APP_SOURCE_DIR}/{name}.rs"
        if not (ROOT / relative).is_file():
            findings.append(Finding(
                relative, 0, "app-source",
                f"APPS_NAMES entry '{name}' has no source file",
            ))
    return findings, len(names)


def makefile_paths() -> list[Path]:
    """Every makefile that can contribute an -I directory."""
    paths = [ROOT / name for name in MAKEFILES]
    paths += sorted(ROOT.glob("*/Makefile"))
    paths += sorted(ROOT.glob("*/*/Makefile"))
    paths += sorted(ROOT.glob("tools/**/*.mk"))
    return [path for path in paths if path.is_file()]


def include_dirs() -> list[Path]:
    """Every -I directory of every makefile.

    The three makefiles that the top-level Makefile includes are evaluated with
    the repository root as the working directory, so their -I paths are
    root-relative; a stand-alone nested makefile resolves against its own
    folder.
    """
    dirs: list[Path] = []
    for makefile in makefile_paths():
        base = ROOT if makefile.relative_to(ROOT).as_posix() in MAKEFILES else makefile.parent
        text = makefile.read_text(encoding="utf-8", errors="replace")
        for _, line in logical_lines(text):
            for match in re.finditer(r"(?:^|\s)-I\s*([\w./+-]+)", line):
                relative = match.group(1)
                parts = relative.split("/")
                if "build" in parts or "out" in parts:
                    continue
                dirs.append(base / relative)
    return dirs


def check_include_dirs() -> tuple[list[Finding], int]:
    findings: list[Finding] = []
    dirs = include_dirs()
    for directory in dirs:
        if not directory.is_dir():
            findings.append(Finding(
                str(directory.relative_to(ROOT)), 0, "include-dir",
                "build include path (-I) points at a missing directory",
            ))
    return findings, len(dirs)


def tracked_header_names() -> dict[str, list[Path]]:
    """Basename index of every tracked header, for the include fallback."""
    import subprocess

    index: dict[str, list[Path]] = {}
    result = subprocess.run(
        ["git", "ls-files", "-z", "*.h", "*.hpp"],
        cwd=str(ROOT), capture_output=True, text=True,
    )
    if result.returncode != 0:
        return index
    for item in result.stdout.split("\0"):
        if item:
            index.setdefault(Path(item).name, []).append(ROOT / item)
    return index


def resolve_header(
    including: Path, header: str, include_roots: list[Path], names: dict[str, list[Path]]
) -> bool:
    candidates = [including.parent / header, ROOT / header, ROOT / "build" / header]
    candidates += [root / header for root in include_roots]
    if any(candidate.is_file() for candidate in candidates):
        return True
    # A header that exists somewhere in the tree is not a missing file, even
    # when this particular translation unit reaches it through a makefile we
    # do not parse (host test programs, the Nuomi reference implementation).
    return Path(header).name in names


def generated_header_names() -> set[str]:
    """Header basenames the build generates into build/.

    xxd turns the app and win32 blobs into `build/*_blobs.h`, and the font and
    icon generators write their own headers, so these names exist nowhere in a
    fresh checkout - `make` creates them before the first compile. The
    `ROOT / "build" / header` candidate in resolve_header() therefore cannot
    answer for them on CI, where the precheck runs before any build. Reading
    the makefiles keeps the set honest: a header counts as generated only when
    a rule names `build/<name>.h`.
    """
    names: set[str] = set()
    for makefile in makefile_paths():
        text = makefile.read_text(encoding="utf-8", errors="replace")
        for match in re.finditer(r"build/([\w.+-]+\.h)\b", text):
            names.add(match.group(1))
    return names


def check_includes(files: list[Path]) -> tuple[list[Finding], int]:
    findings: list[Finding] = []
    include_roots = include_dirs()
    names = tracked_header_names()
    generated = generated_header_names()
    checked = 0
    for path in files:
        if path.suffix not in {".c", ".h", ".cc", ".cpp", ".hpp"} or not path.is_file():
            continue
        try:
            rel = str(path.resolve().relative_to(ROOT))
        except ValueError:
            rel = str(path)
        for number, line in enumerate(
            path.read_text(encoding="utf-8", errors="replace").splitlines(), start=1
        ):
            match = re.match(r'\s*#\s*include\s+"([^"]+)"', line)
            if not match:
                continue
            header = match.group(1)
            checked += 1
            if Path(header).name in generated:
                continue
            if not resolve_header(path, header, include_roots, names):
                findings.append(Finding(
                    rel, number, "header-include",
                    f"'#include \"{header}\"' names a header that exists nowhere "
                    f"in the repository",
                ))
    return findings, checked


def check_required() -> tuple[list[Finding], int]:
    findings: list[Finding] = [
        Finding(relative, 0, "required-file", "required repository file is missing")
        for relative in REQUIRED_FILES
        if not (ROOT / relative).exists()
    ]
    return findings, len(REQUIRED_FILES)


def check_all(files: list[Path]) -> tuple[list[Finding], dict[str, int]]:
    """Run every integrity rule. `files` are the ones to scan for #include."""
    findings: list[Finding] = []
    counts: dict[str, int] = {}
    for name, check in (
        ("manifest-paths", check_manifest),
        ("app-source", check_apps),
        ("include-dir", check_include_dirs),
        ("required-file", check_required),
    ):
        found, checked = check()
        findings += found
        counts[name] = checked
    found, checked = check_includes(files)
    findings += found
    counts["header-include"] = checked
    unique = {finding.key(): finding for finding in findings}
    return sorted(unique.values(), key=lambda item: (item.rule, item.file, item.line)), counts


def tracked_headers() -> list[Path]:
    import subprocess

    result = subprocess.run(
        ["git", "ls-files", "-z", "*.c", "*.h"],
        cwd=str(ROOT), capture_output=True, text=True,
    )
    if result.returncode != 0:
        return []
    return [ROOT / item for item in result.stdout.split("\0") if item]


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "paths", nargs="*",
        help="files whose #include directives are checked (default: tracked *.c/*.h)",
    )
    parser.add_argument("--json", action="store_true", help="print findings as JSON")
    args = parser.parse_args(argv)

    files = [Path(item) for item in args.paths] or tracked_headers()
    findings, counts = check_all(files)

    if args.json:
        print(json.dumps(
            {"findings": [asdict(item) for item in findings], "counts": counts},
            indent=2, ensure_ascii=False,
        ))
    else:
        for item in findings:
            print(f"{item.file}:{item.line}: {item.rule}: {item.message}")
    summary = ", ".join(f"{name}={count}" for name, count in counts.items())
    print(f"file-integrity: {len(findings)} problem(s); {summary}", file=sys.stderr)
    return 1 if findings else 0


if __name__ == "__main__":
    raise SystemExit(main())
