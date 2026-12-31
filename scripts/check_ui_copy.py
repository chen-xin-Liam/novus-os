#!/usr/bin/env python3
"""Novus OS 界面文案规范检查（中英双语源 strings*.toml）。

检查项：
1. zh/en 非空、成对存在；同一 zh 不出现冲突 en；
2. zh/en 的占位符集合一致（{0}、%s、%d、%1$s）；
3. 禁止 TODO/FIXME/XXX/TBD/lorem/placeholder 等调试或占位文本；
4. 中文文案中相邻汉字不得使用半角 , ; : ! ?（应用全角标点，数字/URL 例外）；
5. 英文文案不得夹带汉字；
6. 按钮/菜单通用词不得使用含糊的「确定/OK」（已有“成功→OK”属状态文本，不在此列）。
"""
import pathlib
import re
import sys
import tomllib

ROOT = pathlib.Path(__file__).resolve().parent.parent
FILES = [ROOT / "tools/langgen/strings.toml", ROOT / "tools/langgen/strings_m11.toml"]
PH = re.compile(r"\{\d+\}|%(?:\d+\$)?[sdif%]")
FORBIDDEN = re.compile(r"\b(TODO|FIXME|XXX|TBD)\b|lorem|placeholder|占位符|测试文本", re.I)
ASCII_PUNCT = re.compile(r"[\u4e00-\u9fff][,;:!?]|[,;:!?][\u4e00-\u9fff]")
CJK = re.compile(r"[\u4e00-\u9fff]")


def main() -> int:
    errors = []
    seen = {}
    total = 0
    for path in FILES:
        data = tomllib.loads(path.read_text(encoding="utf-8"))
        items = data.get("string", [])
        if not isinstance(items, list):
            errors.append(f"{path.name}: missing [[string]] array")
            continue
        for i, item in enumerate(items, 1):
            total += 1
            zh = item.get("zh", "")
            en = item.get("en", "")
            loc = f"{path.name}#{i} {zh!r}"
            if not isinstance(zh, str) or not zh.strip():
                errors.append(f"{path.name}#{i}: empty zh")
                continue
            if not isinstance(en, str) or not en.strip():
                errors.append(f"{loc}: empty en")
                continue
            if zh in seen and seen[zh] != en:
                errors.append(f"{loc}: duplicate zh with conflicting en {seen[zh]!r} vs {en!r}")
            seen[zh] = en
            if PH.findall(zh) != PH.findall(en):
                errors.append(f"{loc}: placeholder mismatch zh={PH.findall(zh)} en={PH.findall(en)}")
            for label, text in (("zh", zh), ("en", en)):
                if FORBIDDEN.search(text):
                    errors.append(f"{loc}: forbidden debug/placeholder text in {label}: {text!r}")
            if ASCII_PUNCT.search(zh):
                errors.append(f"{loc}: half-width punctuation next to Chinese in zh")
            if CJK.search(en):
                errors.append(f"{loc}: CJK character in en: {en!r}")
            if zh in ("确定", "好的", "是") and en in ("OK", "Ok", "Yes"):
                errors.append(f"{loc}: ambiguous generic confirmation button")
    if errors:
        for e in errors:
            print("FAIL:", e)
        print(f"check_ui_copy: {len(errors)} FAIL / {total} strings")
        return 1
    print(f"check_ui_copy: 0 FAIL / {total} strings")
    return 0


if __name__ == "__main__":
    sys.exit(main())
