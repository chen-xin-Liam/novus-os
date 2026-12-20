#!/usr/bin/env python3
"""Fast hard-gating source checks run by `make check`.

Covers things that are cheap and unambiguous: Python/shell syntax, generated
file drift, obvious repository hygiene problems and a real `cargo check` of
both freestanding Rust crates. Style debt (clippy/rustfmt) is handled by
ci_lint.py with a baseline so existing warnings do not block every change.
"""

from __future__ import annotations

import ast
import json
import re
from pathlib import Path

from ci_common import (
    BASELINE, ROOT, cargo_env, dump_json, ensure_out,
    generated_drift, report, run,
)
from check_version_consistency import run_checks as check_version
from hostbash import host_bash, is_stub

SKIP_DIRS = {".git", "build", "out", "esp", "target", ".codebuddy", ".vscode", ".trae"}
MAX_TRACKED_BYTES = 10 * 1024 * 1024


def tracked_files() -> list[Path] | None:
    result = run(["git", "ls-files", "-z"])
    if result.returncode != 0:
        return None
    return [Path(item) for item in result.stdout.split("\0") if item]


def source_files(files: list[Path], suffix: str | None = None) -> list[Path]:
    chosen = []
    for path in files:
        if suffix and path.suffix != suffix:
            continue
        if any(part in SKIP_DIRS for part in path.parts):
            continue
        chosen.append(path)
    return chosen


def check_python(files: list[Path]) -> tuple[bool, str]:
    broken = []
    for path in source_files(files, ".py"):
        try:
            ast.parse(path.read_bytes(), filename=str(path))
        except (SyntaxError, UnicodeDecodeError) as exc:
            broken.append(f"{path}: {exc}")
    ok = not broken
    return ok, f"{len(source_files(files, '.py'))} files" if ok else "; ".join(broken[:5])


def check_shell(files: list[Path]) -> tuple[bool, str]:
    broken = []
    scripts = source_files(files, ".sh")
    bash = host_bash()
    if is_stub(bash):
        # One honest line beats one bogus failure per script: the launcher
        # exits 1 for every file it is handed, syntax or no syntax.
        return False, f"no POSIX bash for -n checks (resolved {bash!r}); set NOVUS_HOST_BASH"
    for path in scripts:
        result = run([bash, "-n", str(path)])
        if result.returncode != 0:
            broken.append(f"{path}: {result.stderr.strip().splitlines()[0]}")
    return not broken, f"{len(scripts)} files" if not broken else "; ".join(broken[:5])


def check_generated() -> tuple[bool, str]:
    current = generated_drift()
    if not BASELINE.is_file():
        ok = not current
        return ok, "baseline missing; run make check-lint-update" if not ok else "theme + language tables current"
    known = set(json.loads(BASELINE.read_text(encoding="utf-8")).get("generated", []))
    new = sorted(set(current) - known)
    fixed = sorted(known - set(current))
    if new:
        return False, "new drift: " + ", ".join(new)
    detail = "theme + language tables current"
    if fixed:
        detail += f" (fixed: {', '.join(fixed)})"
    if current:
        detail += f" ({len(current)} known stale file(s) baselined)"
    return True, detail


def check_hygiene(files: list[Path]) -> tuple[bool, str]:
    problems: list[str] = []
    for path in files:
        if any(part in SKIP_DIRS for part in path.parts) or not path.is_file():
            continue
        try:
            raw = path.read_bytes()
        except OSError as exc:
            problems.append(f"{path}: unreadable ({exc})")
            continue

        name = path.name.lower()
        if name.endswith((".key", ".p12", ".pfx", ".p8")) or name.startswith("id_rsa"):
            problems.append(f"{path}: private key material")
        elif name.endswith(".pem") and b"PRIVATE KEY-----" in raw:
            problems.append(f"{path}: PEM contains a private key")
        if len(raw) > MAX_TRACKED_BYTES:
            problems.append(f"{path}: {len(raw)} bytes exceeds the {MAX_TRACKED_BYTES} limit")
        if b"\0" in raw:
            continue
        text = raw.decode("utf-8", errors="replace")
        # A marker only counts at column 0 with its usual trailing branch
        # label. A plain substring test would flag this checker's own source.
        if re.search(r"^(?:<{7}(?: |$)|\={7}$|>{7}(?: |$))", text, re.M):
            problems.append(f"{path}: unresolved merge conflict marker")
        if path.suffix == ".sh" and b"\r\n" in raw:
            problems.append(f"{path}: CRLF line endings in a shell script")
    return not problems, "no keys, oversized blobs or conflict markers" if not problems else "; ".join(problems[:8])


def check_c_style(files: list[Path]) -> tuple[bool, str]:
    """checkpatch-style whitespace rules over tracked C sources and headers."""
    problems: list[str] = []
    sources = [p for p in source_files(files) if p.suffix in (".c", ".h")]
    for path in sources:
        try:
            raw = path.read_bytes()
        except OSError as exc:
            problems.append(f"{path}: unreadable ({exc})")
            continue
        if b"\r\n" in raw:
            problems.append(f"{path}: CRLF line endings")
            continue
        if raw and not raw.endswith(b"\n"):
            problems.append(f"{path}: missing final newline")
        for lineno, line in enumerate(raw.decode("utf-8", errors="replace").splitlines(), 1):
            if line.rstrip() != line:
                problems.append(f"{path}:{lineno}: trailing whitespace")
                break
            if line.startswith("\t"):
                problems.append(f"{path}:{lineno}: tab indentation")
                break
    return not problems, f"{len(sources)} C/H files" if not problems else "; ".join(problems[:8])


# Deliberately narrow: prose comments often mention a code symbol, so only
# line-leading statements and directives are treated as commented-out code.
COMMENTED_CODE = re.compile(
    r"^\s*//\s*(?:#(?:include|define|if|ifdef|ifndef|pragma)\b|"
    r"return\b|if\s*\(|for\s*\(|while\s*\(|switch\s*\(|"
    r"let\s+\w+\s*=|fn\s+\w+\s*\(|pub\s+fn\s+\w+\s*\()"
)
DISABLED_BLOCK = re.compile(r"^\s*#\s*if\s+0\b")


def check_commented_code(files: list[Path]) -> tuple[bool, str]:
    """Reject commented-out statements and #if 0 blocks (item 0004)."""
    problems: list[str] = []
    sources = [p for p in source_files(files) if p.suffix in (".c", ".h", ".rs")]
    for path in sources:
        try:
            text = path.read_text(encoding="utf-8", errors="replace")
        except OSError as exc:
            problems.append(f"{path}: unreadable ({exc})")
            continue
        for lineno, line in enumerate(text.splitlines(), 1):
            if COMMENTED_CODE.match(line):
                problems.append(f"{path}:{lineno}: commented-out code")
                break
            if path.suffix != ".rs" and DISABLED_BLOCK.match(line):
                problems.append(f"{path}:{lineno}: #if 0 disabled block")
                break
    return not problems, f"{len(sources)} C/H/RS files" if not problems else "; ".join(problems[:8])


QUOTED_INCLUDE = re.compile(r'^[ \t]*#[ \t]*include[ \t]*"([^"]+)"')


def include_dirs() -> list[Path]:
    """The -I search path from the Makefile's INC assignment, in order."""
    makefile = (ROOT / "Makefile").read_text(encoding="utf-8", errors="replace")
    match = re.search(r"^INC\s*:=\s*((?:[^\n]*\\\n)*[^\n]*)", makefile, re.M)
    if match is None:
        return []
    return [ROOT / item for item in re.findall(r"-I(\S+)", match.group(1))]


def check_include_cycles(files: list[Path]) -> tuple[bool, str]:
    """Reject cycles in the quoted local-header graph (item 0017)."""
    sources = [p for p in source_files(files) if p.suffix in (".c", ".h")]
    known = {str(p) for p in sources}
    search = include_dirs()
    edges: dict[str, list[str]] = {name: [] for name in known}
    for path in sources:
        rel = str(path)
        for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
            match = QUOTED_INCLUDE.match(line)
            if not match or not match.group(1).endswith(".h"):
                continue
            name = match.group(1)
            candidates = [ROOT / path.parent / name, *(directory / name for directory in search)]
            for candidate in candidates:
                try:
                    target = str(candidate.resolve().relative_to(ROOT))
                except (OSError, ValueError):
                    continue
                if target in known:
                    edges[rel].append(target)
                    break

    state: dict[str, int] = {}
    stack: list[str] = []
    cycle: list[str] = []

    def visit(node: str) -> None:
        state[node] = 1
        stack.append(node)
        for nxt in edges.get(node, ()):
            if state.get(nxt, 0) == 0:
                visit(nxt)
            elif state.get(nxt) == 1 and not cycle:
                start = stack.index(nxt)
                cycle.extend(stack[start:] + [nxt])
        stack.pop()
        state[node] = 2

    for node in known:
        if state.get(node, 0) == 0 and not cycle:
            visit(node)
    if cycle:
        return False, " -> ".join(cycle)
    return True, f"{len(known)} files, {sum(map(len, edges.values()))} include edges, acyclic"


def check_toolchain(files: list[Path]) -> tuple[bool, str]:
    """Verify the host toolchain against the pinned deps.lock entries."""
    lock = ROOT / "deps.lock"
    if not lock.is_file():
        return False, "deps.lock is missing"
    import subprocess
    import shutil
    problems = []
    checked = 0
    for raw in lock.read_text(encoding="utf-8").splitlines():
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        parts = line.split()
        if len(parts) != 3:
            problems.append(f"malformed deps.lock line: {raw!r}")
            continue
        kind, name, pinned = parts
        binary = shutil.which(name)
        if binary is None:
            if kind == "toolchain":
                problems.append(f"{name}: not found on PATH")
            continue
        result = subprocess.run([binary, "--version"], capture_output=True,
                                text=True, timeout=30)
        output = (result.stdout or result.stderr or "").strip().splitlines()
        reported = output[0] if output else ""
        checked += 1
        pattern = rf"(?<![0-9A-Za-z._-]){re.escape(pinned)}(?![0-9A-Za-z._-])"
        if re.search(pattern, reported) is None:
            problems.append(f"{name}: expected {pinned}, found {reported!r}")
    if problems:
        return False, "; ".join(problems[:6])
    return True, f"{checked} pinned toolchain entries"


RUST_CRATES = (
    ("apps", Path("apps/Cargo.toml"), ("--lib", "--bins")),
    ("novuslib-rs", Path("lib/novuslib-rs/Cargo.toml"), ("--lib",)),
)


def check_rust() -> tuple[bool, str]:
    cargo, env = cargo_env()
    failures = []
    for name, manifest, targets in RUST_CRATES:
        result = run(
            [cargo, "check", "--manifest-path", str(manifest), *targets,
             "--target", "x86_64-unknown-none"],
            env=env,
        )
        if result.returncode != 0:
            failures.append((result.stderr + result.stdout).strip()[-1200:])
    return not failures, "apps + novuslib-rs compile for x86_64-unknown-none" if not failures else " | ".join(failures)


def main() -> int:
    ensure_out()
    files = tracked_files()
    if files is None:
        report(False, "git", "cannot list tracked files")
        return 1

    results = []
    for name, func in (
        ("python-syntax", lambda: check_python(files)),
        ("shell-syntax", lambda: check_shell(files)),
        ("generated-drift", check_generated),
        ("repo-hygiene", lambda: check_hygiene(files)),
        ("c-style", lambda: check_c_style(files)),
        ("commented-code", lambda: check_commented_code(files)),
        ("include-graph", lambda: check_include_cycles(files)),
        ("toolchain", lambda: check_toolchain(files)),
        ("version-consistency", check_version),
        ("rust-check", check_rust),
    ):
        try:
            ok, detail = func()
        except Exception as exc:  # keep the other checks useful
            ok, detail = False, f"{type(exc).__name__}: {exc}"
        results.append({"name": name, "ok": ok, "detail": detail})
        report(ok, name, detail if not ok else "")

    dump_json(ROOT / "out" / "ci" / "check.json", {"results": results})
    failed = [item["name"] for item in results if not item["ok"]]
    print(f"check: {len(results) - len(failed)}/{len(results)} passed")
    return 1 if failed else 0


if __name__ == "__main__":
    raise SystemExit(main())
