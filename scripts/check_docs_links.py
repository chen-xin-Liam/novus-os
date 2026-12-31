#!/usr/bin/env python3
"""检查仓库根 README/CONTRIBUTING 与 docs/*.md 的相对链接目标是否存在。

只校验本地相对路径链接（跳过 http/https/#/mailto），按 Markdown 链接语法
提取目标并去掉 anchor；发现缺失即打印 文件 -> 原始链接 并返回 1。
"""
import pathlib
import re
import sys
import urllib.parse

ROOT = pathlib.Path(__file__).resolve().parent.parent
LINK = re.compile(r"(?<!!)\[[^\]]*\]\(([^)\n]+)\)")
SCAN = [ROOT / "README.md", ROOT / "CONTRIBUTING.md", *sorted((ROOT / "docs").glob("*.md"))]


def main() -> int:
    bad = []
    checked = 0
    for path in SCAN:
        if not path.exists():
            continue
        text = path.read_text(encoding="utf-8", errors="ignore")
        for m in LINK.finditer(text):
            raw = m.group(1).strip()
            if raw.startswith(("http://", "https://", "#", "mailto:", "mem:")):
                continue
            target = raw.split("#", 1)[0].strip().strip("<>")
            if not target:
                continue
            checked += 1
            target = urllib.parse.unquote(target)
            if not (path.parent / target).exists():
                bad.append((path.relative_to(ROOT), raw))
    if bad:
        for src, raw in bad:
            print(f"FAIL: {src} -> {raw}")
        print(f"check_docs_links: {len(bad)} broken / {checked} local links")
        return 1
    print(f"check_docs_links: 0 broken / {checked} local links ({len(SCAN)} files)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
