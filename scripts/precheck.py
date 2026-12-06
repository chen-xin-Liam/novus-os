#!/usr/bin/env python3
"""Pre-commit / CI precheck pipeline: five ordered stages, one implementation.

`make precheck` runs this script locally; the GitHub Actions "Precheck"
workflow runs the very same script, once per stage, with the same flags. That
is deliberate: local and CI behaviour cannot drift because there is only one
implementation of each check, not two.

Stages
------
1. environment      toolchain and working-directory preconditions
2. changes          identify the files under analysis and describe them
3. static-analysis  pointer / array out-of-bounds analysis of the C sources
4. file-integrity   every path the build system names must exist
5. summary          aggregate verdict, failed stage and affected files

Scope
-----
``--scope changed`` (default) analyses the files that differ from the base
revision; ``--scope all`` walks the whole tracked tree. The base is
``--base`` / ``PRECHECK_BASE``; without one, the working tree (including
untracked files) is the change set. In CI the workflow passes the branch's
previous head, so a local reproduction is exactly::

    PRECHECK_BASE=<sha> make precheck

Output and exit codes
---------------------
Human-readable lines ``[PASS]/[FAIL] <stage> - <detail>`` go to stdout;
machine-readable results land in ``out/ci/precheck/<stage>.json`` and the
aggregate in ``out/ci/precheck/report.{txt,json}``. GitHub annotations are
emitted when ``GITHUB_ACTIONS=true``, and the step summary is appended to
``$GITHUB_STEP_SUMMARY``.

Exit status: 0 = every stage passed, 1 = at least one stage failed (a blocked
stage counts as failed), 2 = invalid command line (argparse).
"""

from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import time
import unicodedata
import uuid
from pathlib import Path

import precheck_files
import precheck_static
from ci_common import ROOT

OUT_DIR = ROOT / "out" / "ci" / "precheck"
RUN_MARKER = OUT_DIR / "run.json"
SOURCE_SUFFIXES = {".c", ".h"}
ZERO_SHA = re.compile(r"^0+$")
_REPORT_HINT_SHOWN = False

STAGES = (
    ("environment", "环境准备 (environment)"),
    ("changes", "变更文件识别 (changes)"),
    ("static-analysis", "静态分析 (static-analysis)"),
    ("file-integrity", "文件完整性校验 (file-integrity)"),
    ("summary", "综合汇总 (summary)"),
)
STAGE_INDEX = {name: index for index, (name, _) in enumerate(STAGES, start=1)}
STAGE_TITLE = dict(STAGES)

FILE_TYPES = {
    ".c": "C", ".h": "C-header", ".cc": "C++", ".cpp": "C++", ".hpp": "C++",
    ".S": "Assembly", ".s": "Assembly", ".rs": "Rust", ".py": "Python",
    ".sh": "Shell", ".mk": "Makefile", ".yml": "YAML", ".yaml": "YAML",
    ".md": "Doc", ".txt": "Doc", ".toml": "Manifest", ".json": "Data",
    ".nuomi": "Nuomi", ".mochi": "Mochi", ".nuc": "NUC", ".nkm": "NKM",
    ".png": "Image", ".jpg": "Image", ".jpeg": "Image", ".svg": "Image",
    ".ico": "Image", ".ttf": "Font", ".otf": "Font", ".ttc": "Font",
}



# ---------------------------------------------------------------------------
# reporting helpers
# ---------------------------------------------------------------------------
def display_width(text: str) -> int:
    """Terminal cell width, counting CJK characters as two columns."""
    return sum(2 if unicodedata.east_asian_width(char) in "WF" else 1 for char in text)


def pad(text: str, width: int) -> str:
    return text + " " * max(0, width - display_width(text))


def emit(status: str, stage: str, detail: str = "") -> None:
    line = f"[{status}] {stage}"
    if detail:
        line += f" - {detail}"
    print(line, flush=True)


def gha_escape(text: str) -> str:
    return text.replace("%", "%25").replace("\r", "%0D").replace("\n", "%0A")


def annotate(title: str, message: str, file: str = "", line: int = 0) -> None:
    if os.environ.get("GITHUB_ACTIONS") != "true":
        return
    location = ""
    if file:
        location = f" file={gha_escape(file).replace(',', '%2C')}"
        if line:
            location += f",line={line}"
    print(f"::error title={gha_escape(title)}{location}::{gha_escape(message)}", flush=True)


def step_summary(markdown: str) -> None:
    target = os.environ.get("GITHUB_STEP_SUMMARY")
    if not target:
        return
    with open(target, "a", encoding="utf-8") as handle:
        handle.write(markdown.rstrip() + "\n\n")


def warn(message: str) -> None:
    """Report an output problem without aborting the check itself."""
    global _REPORT_HINT_SHOWN
    print(f"precheck: warning: {message}", file=sys.stderr, flush=True)
    if not _REPORT_HINT_SHOWN:
        _REPORT_HINT_SHOWN = True
        print(
            "precheck: hint: the report directory is not writable; every stage is shown "
            "above and the exit code is unaffected. Fix it with "
            "`sudo chown -R \"$(id -un)\" out/ci` or by removing out/ci/precheck.",
            file=sys.stderr, flush=True,
        )


def write_text(path: Path, text: str) -> bool:
    """Write a report artifact; an unwritable directory must not fail the check."""
    try:
        OUT_DIR.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")
        return True
    except OSError as exc:
        try:
            shown = path.relative_to(ROOT)
        except ValueError:
            shown = path
        warn(f"cannot write {shown} ({exc.strerror or exc})")
        return False


def read_marker() -> dict:
    """Run marker of the current pipeline (``{}`` when absent or unreadable)."""
    try:
        data = json.loads(RUN_MARKER.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return {}
    return data if isinstance(data, dict) else {}


def begin_run(fresh: bool) -> str:
    """Id shared by every stage of one run; '' when the marker is unavailable."""
    if not fresh:
        existing = read_marker()
        if existing.get("id"):
            return str(existing["id"])
    marker = {
        "id": uuid.uuid4().hex[:12],
        "started": time.strftime("%Y-%m-%dT%H:%M:%S"),
    }
    if write_text(RUN_MARKER, json.dumps(marker) + "\n"):
        return marker["id"]
    return ""


def write_stage(result: dict, run_id: str) -> None:
    payload = dict(result)
    if run_id:
        payload["run"] = run_id
    write_text(
        OUT_DIR / f"{result['stage']}.json",
        json.dumps(payload, indent=2, ensure_ascii=False) + "\n",
    )


def report_findings(stage: str, findings: list[dict]) -> None:
    for finding in findings:
        location = finding["file"]
        if finding.get("line"):
            location += f":{finding['line']}"
        print(f"    {location}: {finding['rule']}: {finding['message']}", flush=True)
        annotate(
            f"precheck/{stage}/{finding['rule']}", finding["message"],
            finding.get("file", ""), int(finding.get("line") or 0),
        )


# ---------------------------------------------------------------------------
# git plumbing
# ---------------------------------------------------------------------------
def git(*args: str) -> subprocess.CompletedProcess:
    return subprocess.run(
        ["git", *args], cwd=str(ROOT), capture_output=True, text=True,
    )


def git_out(*args: str) -> str:
    result = git(*args)
    return result.stdout if result.returncode == 0 else ""


def git_show(revision: str) -> str:
    """Short description of a revision for the report header."""
    subject = git_out("log", "-1", "--format=%h %s", revision).strip()
    return subject or revision


# ---------------------------------------------------------------------------
# changes
# ---------------------------------------------------------------------------
def classify(path: str) -> str:
    name = Path(path).name
    if name in {"Makefile", "makefile", "GNUmakefile"} or name.endswith(".mk"):
        return "Makefile"
    return FILE_TYPES.get(Path(path).suffix, "Other")


def file_summary(state: str, added: int, deleted: int, old_path: str | None) -> str:
    if state == "A" and added == 0 and deleted == 0:
        return "new empty file"
    if state == "A":
        return f"new file, +{added} line(s)"
    if state == "D":
        return "file deleted"
    if state == "R":
        return f"renamed from {old_path}, +{added}/-{deleted}"
    if state == "T":
        return "file type changed"
    return f"+{added}/-{deleted} line(s)"


def parse_numstat(blob: str) -> dict[str, tuple[int, int]]:
    """Parse ``git diff --numstat -z`` output: path -> (added, deleted)."""
    counters: dict[str, tuple[int, int]] = {}
    fields = [item for item in blob.split("\0")]
    index = 0
    while index < len(fields):
        entry = fields[index]
        if not entry:
            index += 1
            continue
        parts = entry.split("\t")
        if len(parts) < 3:
            index += 1
            continue
        added_text, deleted_text, path = parts[0], parts[1], parts[2]
        if not path:  # rename: the two paths follow as separate fields
            old_path = fields[index + 1] if index + 1 < len(fields) else ""
            path = fields[index + 2] if index + 2 < len(fields) else old_path
            index += 3
        else:
            index += 1
        counters[path] = (
            int(added_text) if added_text.isdigit() else 0,
            int(deleted_text) if deleted_text.isdigit() else 0,
        )
    return counters


def parse_name_status(blob: str) -> list[tuple[str, str, str | None]]:
    """Parse ``git diff --name-status -z``: (state, path, old_path)."""
    fields = [item for item in blob.split("\0") if item]
    records: list[tuple[str, str, str | None]] = []
    index = 0
    while index < len(fields):
        status = fields[index]
        if status[0] in {"R", "C"} and index + 2 < len(fields):
            records.append((status[0], fields[index + 2], fields[index + 1]))
            index += 3
        elif index + 1 < len(fields):
            records.append((status[0], fields[index + 1], None))
            index += 2
        else:
            index += 1
    return records


def untracked_lines(path: Path) -> int:
    try:
        raw = path.read_bytes()
    except OSError:
        return 0
    if b"\0" in raw:
        return 0
    return raw.count(b"\n") + (0 if raw.endswith(b"\n") or not raw else 1)


def resolve_base(explicit: str | None, scope: str) -> tuple[str | None, str]:
    """Return (base revision, human description) for the change set."""
    if scope == "all":
        return None, "whole tracked tree (--scope all)"
    candidate = explicit or os.environ.get("PRECHECK_BASE", "")
    if candidate and not ZERO_SHA.match(candidate):
        if git("rev-parse", "--verify", f"{candidate}^{{commit}}").returncode == 0:
            return candidate, f"{candidate} ({git_show(candidate)})"
    if candidate:
        fallback = git("rev-parse", "--verify", "HEAD~1^{commit}")
        if fallback.returncode == 0:
            return "HEAD~1", "HEAD~1 (base revision unavailable: " + candidate[:12] + ")"
    return None, "working tree vs HEAD (local mode)"


def collect_changes(scope: str, base: str | None) -> dict:
    """Identify the change set; returns records, paths and a description."""
    base_revision, base_text = resolve_base(base, scope)
    if scope == "all":
        listed = git_out("ls-files", "-z")
        paths = [item for item in listed.split("\0") if item]
        records = [
            {
                "path": path, "state": "ALL", "type": classify(path),
                "added": 0, "deleted": 0, "old_path": None,
                "summary": "tracked file (full-tree scope)",
            }
            for path in paths
        ]
        return {"ok": True, "error": "", "scope": scope, "base": base_text,
                "records": records, "files": paths}

    if base_revision is not None:
        head = git("rev-parse", "--verify", "HEAD")
        if head.returncode != 0:
            return {"ok": False, "error": f"cannot resolve HEAD: {head.stderr.strip()}",
                    "scope": scope, "base": base_text, "records": [], "files": []}
        diff = git("diff", "--name-status", "-z", "-M", base_revision, "HEAD")
        if diff.returncode != 0:
            return {"ok": False, "error": f"git diff failed: {diff.stderr.strip()}",
                    "scope": scope, "base": base_text, "records": [], "files": []}
        counters = parse_numstat(git_out("diff", "--numstat", "-z", "-M", base_revision, "HEAD"))
        entries = parse_name_status(diff.stdout)
    else:
        status = git("status", "--porcelain=v1", "-z", "--untracked-files=all")
        if status.returncode != 0:
            return {"ok": False, "error": f"git status failed: {status.stderr.strip()}",
                    "scope": scope, "base": base_text, "records": [], "files": []}
        counters = parse_numstat(git_out("diff", "--numstat", "-z", "HEAD"))
        entries = []
        fields = [item for item in status.stdout.split("\0") if item]
        index = 0
        while index < len(fields):
            entry = fields[index]
            code, path = entry[:2], entry[3:]
            if code[0] in {"R", "C"} and index + 1 < len(fields):
                entries.append((code[0], path, fields[index + 1]))
                index += 2
                continue
            state = "A" if code == "??" else (code.strip() or "M")[0]
            entries.append((state, path, None))
            index += 1

    records = []
    for state, path, old_path in entries:
        added, deleted = counters.get(path, (0, 0))
        absolute = ROOT / path
        if state == "A" and path not in counters and absolute.is_file():
            added = untracked_lines(absolute)
        records.append({
            "path": path, "state": state, "type": classify(path),
            "added": added, "deleted": deleted, "old_path": old_path,
            "summary": file_summary(state, added, deleted, old_path),
        })

    files = [record["path"] for record in records if (ROOT / record["path"]).is_file()]
    return {"ok": True, "error": "", "scope": scope, "base": base_text,
            "records": records, "files": files}


def changes_table(records: list[dict]) -> str:
    if not records:
        return "  (no files in the change set)"
    width_state = max(5, max(len(record["state"]) for record in records))
    width_type = max(4, max(len(record["type"]) for record in records))
    width_added = max(5, max(len(str(record["added"])) for record in records))
    width_deleted = max(7, max(len(str(record["deleted"])) for record in records))
    header = (
        f"  {'state':<{width_state}}  {'type':<{width_type}}  "
        f"{'added':>{width_added}}  {'deleted':>{width_deleted}}  path"
    )
    lines = [header, "  " + "-" * (len(header) - 2)]
    for record in records:
        lines.append(
            f"  {record['state']:<{width_state}}  {record['type']:<{width_type}}  "
            f"{record['added']:>{width_added}}  {record['deleted']:>{width_deleted}}  "
            f"{record['path']}"
            + (f"  ({record['summary']})" if record["state"] in {"R", "A"} else "")
        )
    return "\n".join(lines)


# ---------------------------------------------------------------------------
# stages
# ---------------------------------------------------------------------------
def finding(file: str, line: int, rule: str, message: str) -> dict:
    return {"file": file, "line": line, "rule": rule, "message": message}


def stage_environment() -> dict:
    findings: list[dict] = []
    notes: list[str] = []

    if sys.version_info < (3, 10):
        findings.append(finding(
            "python", 0, "version",
            f"python {sys.version.split()[0]} is too old; 3.10+ is required",
        ))
    git_version = git_out("--version").strip() or "not found"
    if "not found" in git_version:
        findings.append(finding("git", 0, "missing-tool", "git is required but was not found"))
    make_version = ""
    if shutil.which("make"):
        result = subprocess.run(["make", "--version"], capture_output=True, text=True)
        make_version = result.stdout.splitlines()[0] if result.stdout else "make"
    else:
        findings.append(finding("make", 0, "missing-tool", "make is required but was not found"))

    toplevel = git_out("rev-parse", "--show-toplevel").strip()
    if toplevel and Path(toplevel).resolve() != ROOT:
        findings.append(finding(
            "workspace", 0, "wrong-directory",
            f"run from the repository root ({toplevel}), not a subdirectory",
        ))

    for tool, note in (
        ("cargo", "Rust crate checks (make check) need cargo"),
        ("x86_64-w64-mingw32-gcc", "kernel builds need the mingw cross compiler"),
        ("xxd", "generated blob headers need xxd"),
    ):
        if not shutil.which(tool):
            notes.append(f"{tool} absent ({note})")

    detail = (
        f"python {sys.version.split()[0]}, {git_version}, "
        f"{make_version or 'make missing'}"
    )
    if notes:
        detail += "; optional: " + "; ".join(notes)
    return {"status": "PASS" if not findings else "FAIL",
            "detail": detail, "findings": findings, "files": []}


def stage_changes(scope: str, base: str | None) -> dict:
    changes = collect_changes(scope, base)
    if not changes["ok"]:
        return {"status": "FAIL", "detail": changes["error"], "findings": [], "files": []}

    records = changes["records"]
    print(f"  scope: {changes['scope']}  base: {changes['base']}")
    print(changes_table(records))
    kinds: dict[str, int] = {}
    for record in records:
        kinds[record["type"]] = kinds.get(record["type"], 0) + 1
    added = sum(record["added"] for record in records)
    deleted = sum(record["deleted"] for record in records)
    detail = f"{len(records)} file(s) (+{added}/-{deleted} lines)"
    if kinds:
        detail += ": " + ", ".join(f"{count} {kind}" for kind, count in sorted(kinds.items()))
    step_summary(
        f"### {STAGE_TITLE['changes']}\n\n"
        f"scope `{changes['scope']}`, base `{changes['base']}`, "
        f"{len(records)} file(s), +{added}/-{deleted} lines\n\n"
        "```\n" + changes_table(records) + "\n```"
    )
    return {"status": "PASS", "detail": detail, "findings": [],
            "files": changes["files"], "changes": records,
            "scope": changes["scope"], "base": changes["base"]}


def files_under_analysis(scope: str, base: str | None) -> tuple[list[Path], str]:
    """Return (paths, detail) for the static stage."""
    if scope == "all":
        paths = precheck_static.tracked_sources()
        return paths, "whole tracked tree"
    changes = collect_changes(scope, base)
    if not changes["ok"]:
        raise RuntimeError(changes["error"])
    paths = [ROOT / path for path in changes["files"]]
    return paths, changes["base"]


def stage_static(scope: str, base: str | None) -> dict:
    try:
        paths, scope_text = files_under_analysis(scope, base)
    except RuntimeError as exc:
        return {"status": "FAIL", "detail": str(exc), "findings": [], "files": []}

    sources = [path for path in paths if path.suffix in SOURCE_SUFFIXES]
    findings = precheck_static.analyze(sources)
    payload = [
        finding(item.file, item.line, item.rule, item.message) for item in findings
    ]
    affected = sorted({item["file"] for item in payload})
    detail = (
        f"{len(sources)} C/H source(s) of {len(paths)} file(s) analyzed "
        f"({scope_text}), {len(payload)} finding(s)"
    )
    if len(paths) > len(sources):
        detail += f"; {len(paths) - len(sources)} non-C file(s) not applicable"
    step_summary(
        f"### {STAGE_TITLE['static-analysis']}\n\n"
        f"{detail}.\n\n"
        + ("```\n" + "\n".join(
            f"{item['file']}:{item['line']}: {item['rule']}: {item['message']}"
            for item in payload
        ) + "\n```" if payload else "No definite out-of-bounds access found.")
    )
    return {"status": "PASS" if not payload else "FAIL", "detail": detail,
            "findings": payload, "files": affected}


def stage_files(scope: str, base: str | None) -> dict:
    if scope == "all":
        targets = precheck_static.tracked_sources()
        scope_text = "whole tracked tree"
    else:
        changes = collect_changes(scope, base)
        if not changes["ok"]:
            return {"status": "FAIL", "detail": changes["error"],
                    "findings": [], "files": []}
        targets = [ROOT / path for path in changes["files"]]
        scope_text = changes["base"]

    findings, counts = precheck_files.check_all(targets)
    payload = [
        finding(item.file, item.line, item.rule, item.message) for item in findings
    ]
    affected = sorted({item["file"] for item in payload})
    detail = ", ".join(f"{name}={count}" for name, count in counts.items())
    detail += f" ({scope_text}); {len(payload)} missing file(s)"
    step_summary(
        f"### {STAGE_TITLE['file-integrity']}\n\n"
        f"Checked {detail}.\n\n"
        + ("```\n" + "\n".join(
            f"{item['file']}:{item['line']}: {item['rule']}: {item['message']}"
            for item in payload
        ) + "\n```" if payload else "Every referenced path exists.")
    )
    return {"status": "PASS" if not payload else "FAIL", "detail": detail,
            "findings": payload, "files": affected}


def load_stages(run_id: str, memory: dict[str, dict] | None) -> list[dict]:
    """Collect stage verdicts: in-process results first, then this run's JSON."""
    results = []
    for name, title in STAGES[:-1]:
        if memory and name in memory:
            results.append(dict(memory[name]) | {"stage": name, "title": title})
            continue
        path = OUT_DIR / f"{name}.json"
        if not path.is_file():
            results.append({
                "stage": name, "title": title, "status": "BLOCKED",
                "detail": "stage did not run", "findings": [], "files": [],
            })
            continue
        try:
            data = json.loads(path.read_text(encoding="utf-8"))
        except (OSError, ValueError) as exc:
            results.append({
                "stage": name, "title": title, "status": "BLOCKED",
                "detail": f"unreadable result ({exc})", "findings": [], "files": [],
            })
            continue
        if run_id and data.get("run") != run_id:
            results.append({
                "stage": name, "title": title, "status": "BLOCKED",
                "detail": "stale result from an earlier run", "findings": [], "files": [],
            })
            continue
        results.append({
            "stage": name, "title": title, "status": data.get("status", "FAIL"),
            "detail": data.get("detail", ""), "findings": data.get("findings", []),
            "files": data.get("files", []),
        })
    return results


def stage_summary(run_id: str, memory: dict[str, dict] | None = None) -> dict:
    results = load_stages(run_id, memory)
    width = max(len(title) for _, title in STAGES[:-1])
    rows = []
    for result in results:
        rows.append(
            f"  {STAGE_INDEX[result['stage']]}. {pad(result['title'], width)}  "
            f"{result['status']:<7}  {len(result['findings']):>3} finding(s)  "
            f"{result['detail']}"
        )
    failed = [result for result in results if result["status"] != "PASS"]
    affected = sorted({path for result in failed for path in result["files"]})
    verdict = "PASS" if not failed else "FAIL"

    table = "\n".join(rows)
    outcome = [
        f"result: {verdict} — {len(results) - len(failed)}/{len(results)} "
        f"check stage(s) passed"
    ]
    if failed:
        outcome.append("failed stage(s): " + ", ".join(
            f"{result['title']} [{result['status']}]" for result in failed
        ))
        if affected:
            outcome.append("affected file(s):")
            outcome += [f"  - {path}" for path in affected]
        else:
            outcome.append("affected file(s): none (stage-level failure)")

    summary = (
        "==================== precheck ====================\n"
        + table + "\n" + "\n".join(outcome) + "\n"
    )
    print(summary, end="")

    for result in failed:
        annotate(
            f"precheck/{result['stage']}",
            f"stage failed ({result['status']}): {result['detail']}",
        )
    step_summary(
        f"### {STAGE_TITLE['summary']}\n\n```\n{table}\n```\n\n"
        + "\n".join(f"- {line}" for line in outcome)
    )

    report = {
        "verdict": verdict,
        "run": run_id,
        "stages": results,
        "failed_stages": [result["stage"] for result in failed],
        "affected_files": affected,
    }
    write_text(
        OUT_DIR / "report.json",
        json.dumps(report, indent=2, ensure_ascii=False) + "\n",
    )
    write_text(OUT_DIR / "report.txt", summary)
    return {"status": verdict, "detail": "; ".join(outcome), "findings": [],
            "files": affected}


def execute(
    stage: str,
    scope: str,
    base: str | None,
    run_id: str,
    memory: dict[str, dict] | None = None,
) -> dict:
    started = time.monotonic()
    print(f"--- {STAGE_INDEX[stage]}/{len(STAGES)} {STAGE_TITLE[stage]} ---", flush=True)
    try:
        if stage == "environment":
            outcome = stage_environment()
        elif stage == "changes":
            outcome = stage_changes(scope, base)
        elif stage == "static-analysis":
            outcome = stage_static(scope, base)
        elif stage == "file-integrity":
            outcome = stage_files(scope, base)
        elif stage == "summary":
            outcome = stage_summary(run_id, memory)
        else:
            raise ValueError(f"unknown stage: {stage}")
    except Exception as exc:  # a broken stage must not hide the others
        outcome = {"status": "FAIL", "detail": f"{type(exc).__name__}: {exc}",
                   "findings": [], "files": []}

    result = {
        "stage": stage,
        "index": STAGE_INDEX[stage],
        "title": STAGE_TITLE[stage],
        "status": outcome["status"],
        "detail": outcome.get("detail", ""),
        "findings": outcome.get("findings", []),
        "files": outcome.get("files", []),
        "duration_s": round(time.monotonic() - started, 3),
    }
    for key in ("changes", "scope", "base"):
        if key in outcome:
            result[key] = outcome[key]
    if stage != "summary":
        write_stage(result, run_id)
        emit(result["status"], stage, result["detail"])
        if result["status"] != "PASS":
            report_findings(stage, result["findings"])
            annotate(f"precheck/{stage}", f"stage failed: {result['detail']}")
        if memory is not None:
            memory[stage] = result
    return result


def run_all(scope: str, base: str | None, keep_going: bool) -> int:
    run_id = begin_run(fresh=True)
    blocked = False
    for stale in OUT_DIR.glob("*.json"):
        if stale.name == RUN_MARKER.name:
            continue
        try:
            stale.unlink()
        except OSError:  # left behind by another user: harmless, run ids differ
            blocked = True
    if blocked:
        warn(
            f"cannot clear earlier results in {OUT_DIR.name}/ "
            "(ignored by the run id, not by this run)"
        )
    memory: dict[str, dict] = {}
    for name, _ in STAGES[:-1]:
        result = execute(name, scope, base, run_id, memory)
        if result["status"] != "PASS" and not keep_going:
            print(f"precheck: stage '{name}' failed; later stages are blocked", flush=True)
            break
    summary = execute("summary", scope, base, run_id, memory)
    return 0 if summary["status"] == "PASS" else 1


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Novus precheck pipeline (environment, changes, static analysis, "
                    "file integrity, summary).",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog=__doc__,
    )
    parser.add_argument("--stage", choices=[name for name, _ in STAGES],
                        help="run one stage only (used by the CI workflow)")
    parser.add_argument("--scope", choices=("changed", "all"), default="changed",
                        help="changed files only (default) or the whole tracked tree")
    parser.add_argument("--base", help="revision to diff against (default: PRECHECK_BASE)")
    parser.add_argument("--keep-going", action="store_true",
                        help="run every stage even after one fails (local use)")
    args = parser.parse_args(argv)

    if args.stage == "summary":
        # The summary must never mint a new run id: it aggregates the stages of
        # the run whose marker is on disk (the CI job's earlier steps).
        run_id = str(read_marker().get("id", ""))
        return 0 if execute("summary", args.scope, args.base, run_id)["status"] == "PASS" else 1
    if args.stage:
        run_id = begin_run(fresh=False)
        result = execute(args.stage, args.scope, args.base, run_id)
        return 0 if result["status"] == "PASS" else 1
    return run_all(args.scope, args.base, args.keep_going)


if __name__ == "__main__":
    raise SystemExit(main())
