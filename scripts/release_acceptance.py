#!/usr/bin/env python3
"""Inventory the v2.1 release checklist without editing it or running tests."""

from __future__ import annotations

import argparse
import hashlib
import json
import re
import sys
from collections import Counter
from pathlib import Path
from tempfile import TemporaryDirectory

from gen_version import ROOT, read_version

CHECKLIST = ROOT / "Novus OS 首次正式发行验收清单 v2.1.md"
KNOWN_ISSUES = ROOT / "docs" / "已知问题.md"
TOTAL = 3197
ROW = re.compile(r"\* \[([ x~-])\] ([0-9]{4})｜(\S.*)")
EVIDENCE = re.compile(r"\bEV-[0-9]{8}-[0-9]{2,}\b", re.ASCII)
STATUS = {" ": "pending", "~": "partial", "x": "passed", "-": "deferred"}


def disposition(mark: str, text: str, evidence: list[str], known: set[str]) -> str:
    if mark == "x" and not evidence:
        return "missing_evidence"
    if mark == "-":
        issues = set(re.findall(r"\bKI-[0-9]+\b", text, re.ASCII))
        if not issues or not issues <= known:
            return "missing_known_issue"
        # Require an explicit positive reference. "未簽核" or a to-do
        # mentioning approval must never turn into a mechanical pass.
        if not re.search(r"【已核准延後：[0-9]{4}-[0-9]{2}-[0-9]{2}，"
                         r"[^，】\s]+，EV-[0-9]{8}-[0-9]{2,}】", text):
            return "missing_approval"
    return STATUS[mark]


def inventory() -> dict:
    source = CHECKLIST.read_bytes()
    known = set(re.findall(r"^\|\s*(KI-[0-9]+)\s*\|",
                           KNOWN_ISSUES.read_text(encoding="utf-8"), re.MULTILINE))
    rows = []
    section = ""
    for lineno, line in enumerate(source.decode("utf-8").splitlines(), 1):
        if re.match(r"^#{1,6} ", line):
            section = line.lstrip("# ").replace("\\", "")
        if not line.startswith("* ["):
            continue
        match = ROW.fullmatch(line)
        if not match:
            raise ValueError(f"line {lineno}: malformed item")
        mark, number, description = match.groups()
        expected = len(rows) + 1
        if int(number) != expected or expected > TOTAL:
            raise ValueError(f"line {lineno}: expected {expected:04d}, found {number}")
        evidence = sorted(set(EVIDENCE.findall(description)))
        status = disposition(mark, description, evidence, known)
        rows.append({"id": number, "line": lineno, "section": section,
                     "mark": mark, "status": status, "evidence": evidence,
                     "text": description})
    if len(rows) != TOTAL:
        raise ValueError(f"expected {TOTAL} items, found {len(rows)}")

    counts = Counter(row["status"] for row in rows)
    blockers = [row["id"] for row in rows if row["status"] not in ("passed", "deferred")]
    return {
        "version": read_version()["NOVUS_VERSION"],
        "source": CHECKLIST.name,
        "sha256": hashlib.sha256(source).hexdigest(),
        "total": len(rows),
        "counts": {key: counts[key] for key in (*STATUS.values(), "missing_evidence",
                                              "missing_known_issue", "missing_approval")},
        "pass_percent": round(100 * counts["passed"] / len(rows), 2),
        "blockers": blockers,
        "items": rows,
    }


def markdown(report: dict) -> str:
    counts = report["counts"]
    blocked = len(report["blockers"])
    lines = [
        f"# Novus OS {report['version']} 首發驗收盤點",
        "",
        f"共 {report['total']} 項，帶證據編號的通過項 {counts['passed']} "
        f"（{report['pass_percent']:.2f}%），阻塞 {blocked} 項。",
        "",
        "按清單標記與引用統計。仍須人工核對證據內容、延後理由與簽核。"
        "報表不代表執行過測試或核准發行。",
        "",
        f"來源 `{report['source']}`，SHA-256 `{report['sha256']}`。",
        "",
        "| 章節 | 通過 | 部分 | 未驗證 | 延後 | 引用不全 |",
        "|---|---:|---:|---:|---:|---:|",
    ]
    sections = {}
    for row in report["items"]:
        sections.setdefault(row["section"], Counter())[row["status"]] += 1
    for section, stats in sections.items():
        title = section.replace("|", r"\|")
        missing = sum(v for k, v in stats.items() if k.startswith("missing_"))
        lines.append(f"| {title} | {stats['passed']} | {stats['partial']} | "
                     f"{stats['pending']} | {stats['deferred']} | {missing} |")
    lines += ["", "## 阻塞項目", ""]
    last = None
    for row in report["items"]:
        if row["status"] in ("passed", "deferred"):
            continue
        if last != row["section"]:
            last = row["section"]
            lines += ["", f"### {last}", ""]
        lines.append(f"- {row['id']}（{row['status']}，第 {row['line']} 行） {row['text']}")
    return "\n".join(lines) + "\n"


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--gate", action="store_true", help="exit 1 on unresolved items")
    parser.add_argument("--out", type=Path, default=ROOT / "out" / "acceptance")
    args = parser.parse_args()
    try:
        report = inventory()
        args.out.mkdir(parents=True, exist_ok=True)
        with TemporaryDirectory(dir=args.out) as scratch:
            data = Path(scratch) / "acceptance.json"
            summary = Path(scratch) / "acceptance.md"
            data.write_bytes((json.dumps(report, ensure_ascii=False, indent=2) + "\n").encode())
            summary.write_bytes(markdown(report).encode())
            data.replace(args.out / data.name)
            summary.replace(args.out / summary.name)
    except (OSError, ValueError) as error:
        print(f"acceptance: {error}", file=sys.stderr)
        return 2
    print(f"{report['total']} items, {report['pass_percent']:.2f}% passed, "
          f"{len(report['blockers'])} blocking; reports in {args.out}")
    return 1 if args.gate and report["blockers"] else 0


if __name__ == "__main__":
    sys.exit(main())
