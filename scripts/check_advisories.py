#!/usr/bin/env python3
"""Novus OS 依赖安全公告离线核对门禁。

读取 security/cve-review.json，检查：
1. 每个纳管组件都有名称、版本、许可证、状态与 known_advisories 字段；
2. 不存在未关闭的 high/critical 公告；
3. 复核日期未过期（默认以本机日期为准，可用 --today YYYY-MM-DD 覆盖）。
在线公告查询是人工步骤，结果回填到该 JSON；本脚本不访问网络。
"""
import argparse
import datetime
import json
import pathlib
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
LEDGER = ROOT / "security" / "cve-review.json"


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--today", default=datetime.date.today().isoformat())
    args = ap.parse_args()
    try:
        data = json.loads(LEDGER.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        print(f"check_advisories: cannot read ledger: {exc}")
        return 1
    errors = []
    if data.get("schema") != 1:
        errors.append("schema must be 1")
    try:
        reviewed = datetime.date.fromisoformat(data["reviewed_on"])
        due = datetime.date.fromisoformat(data["next_review_due"])
        today = datetime.date.fromisoformat(args.today)
    except (KeyError, ValueError) as exc:
        print(f"check_advisories: invalid date field: {exc}")
        return 1
    if due < reviewed:
        errors.append("next_review_due is earlier than reviewed_on")
    if today > due:
        errors.append(f"review overdue: due {due}, today {today}")
    comps = data.get("components")
    if not isinstance(comps, list) or not comps:
        errors.append("components must be a non-empty list")
        comps = []
    seen = set()
    for i, c in enumerate(comps):
        for key in ("name", "version", "license", "known_advisories", "status"):
            if key not in c or c[key] in ("", None):
                errors.append(f"component[{i}] missing {key}")
        if c.get("name") in seen:
            errors.append(f"duplicate component {c.get('name')!r}")
        seen.add(c.get("name"))
        advs = c.get("known_advisories")
        if not isinstance(advs, list):
            errors.append(f"component[{i}] known_advisories must be a list")
            continue
        for adv in advs:
            if not isinstance(adv, dict) or not adv.get("id"):
                errors.append(f"component[{i}] malformed advisory entry")
                continue
            if not adv.get("fixed") and str(adv.get("severity", "")).lower() in ("high", "critical"):
                errors.append(f"{c['name']}: open {adv['severity']} advisory {adv['id']}")
    if errors:
        for e in errors:
            print(f"FAIL: {e}")
        print(f"check_advisories: {len(errors)} FAIL")
        return 1
    print(f"check_advisories: {len(comps)} components clean, reviewed {reviewed}, next due {due}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
