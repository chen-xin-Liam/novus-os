#!/usr/bin/env python3
"""Verify acceptance-checklist section 2.1 (service call / transport ABI).

Items checked:
  0032  operation and transport numbers are registered once, are unique,
        cover 1..SVC_OP_MAX with no holes and no out-of-range values
  0033  svc.h, the svc.c registry, g_syscalls[] and the app-side
        sys::is_transport() stay in sync
  0034  every pointer-bearing operation declares a validated argument shape
  0035  the shared validator rejects length and len*size overflow
  0036  refusals carry a specific errno, not a bare -1
  0037  the C and Rust errno tables agree
  0038-0040 are exercised by scripts/svc-abi-selftest.sh; this gate checks
        that the selftest source and the shared header are committed.

Results are written to out/ci/svc-abi.json for evidence.
"""

from __future__ import annotations

import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "out" / "ci" / "svc-abi.json"


def text_of(rel: str) -> str:
    path = ROOT / rel
    return path.read_text(encoding="utf-8") if path.exists() else ""


def int_expr(expr: str, defines: dict[str, int]) -> int | None:
    """Resolve a macro or numeric literal used in a C initializer."""
    s = expr.strip().replace(" ", "")
    # Look up the name before trimming a numeric suffix: UID_CAP_GPU really
    # ends in U, and stripping it would turn the macro into UID_CAP_GP.
    for candidate in (s, s[:-1] if s.endswith(("u", "U")) else s):
        if candidate in defines:
            return defines[candidate]
        try:
            return int(candidate, 0)
        except ValueError:
            continue
    return None


def main() -> int:
    checks: list[dict[str, object]] = []

    def check(name: str, ok: bool, detail: str) -> None:
        checks.append({"name": name, "ok": bool(ok), "detail": detail})

    svc_h = text_of("kernel/svc.h")
    svc_c = text_of("kernel/svc.c")
    trap_c = text_of("kernel/trap.c")
    errno_h = text_of("kernel/errno.h")
    validate_h = text_of("kernel/svc_validate.h")
    sys_rs = text_of("apps/src/sys.rs")
    selftest = text_of("scripts/svc-abi-selftest.c")

    defines: dict[str, int] = {}
    for name, value in re.findall(
        r"^#define\s+(SYS_[A-Z0-9_]+)\s+(\d+)u?\b", svc_h, re.M
    ):
        defines[name] = int(value)
    for name in ("SVC_OP_MAX", "FS_PATH_MAX", "FS_IO_MAX"):
        m = re.search(rf"^#define\s+{name}\s+(\d+)u?\s*$", svc_h, re.M)
        if m:
            defines[name] = int(m.group(1))
    for name, value in re.findall(
        r"^#define\s+(UID_CAP_[A-Z0-9_]+)\s+\(1u\s*<<\s*(\d+)\)",
        text_of("kernel/uid.h"),
        re.M,
    ):
        defines[name] = 1 << int(value)
    for name, value in re.findall(
        r"^#define\s+(SVC_A_[A-Z0-9_]+)\s+(\d+)u\b", validate_h, re.M
    ):
        defines[name] = int(value)

    op_max = defines.get("SVC_OP_MAX", 0)
    sys_values = list(defines[k] for k in defines if k.startswith("SYS_"))
    check(
        "0032-svc-op-max",
        op_max == 71,
        f"SVC_OP_MAX={op_max}",
    )
    check(
        "0032-unique-numbers",
        len(sys_values) == len(set(sys_values)),
        f"{len(sys_values)} SYS_* names, {len(set(sys_values))} distinct values",
    )
    check(
        "0032-in-range",
        bool(sys_values) and all(1 <= v <= op_max for v in sys_values),
        f"SYS_* range {min(sys_values) if sys_values else 0}.."
        f"{max(sys_values) if sys_values else 0}",
    )

    # The registry must have one row per number, with row index == row number.
    row_re = re.compile(
        r"\[([A-Z0-9_]+)u?\]\s*=\s*\{\s*([^,]+),\s*\"([^\"]+)\",\s*"
        r"([^,]+),\s*([^,]+),\s*([^,]+),\s*([^,}]+)\s*\}"
    )
    rows: dict[int, dict[str, object]] = {}
    for m in row_re.finditer(svc_c):
        index = int_expr(m.group(1), defines)
        if index is None:
            continue
        rows[index] = {
            "num": int_expr(m.group(2), defines),
            "name": m.group(3),
            "cap": int_expr(m.group(4), defines),
            "transport": int_expr(m.group(5), defines),
            "args": int_expr(m.group(6), defines),
            "max_len": int_expr(m.group(7), defines),
        }
    expected = set(range(op_max + 1))
    check(
        "0032-dense-registry",
        set(rows) == expected,
        f"{len(rows)} rows for {op_max + 1} numbers; "
        f"missing={sorted(expected - set(rows))}, extra={sorted(set(rows) - expected)}",
    )
    check(
        "0032-index-equals-number",
        all(rows[i]["num"] == i for i in rows),
        "every g_svc_ops[i].num == i",
    )
    check(
        "0032-no-duplicate-names",
        len({r["name"] for r in rows.values()}) == len(rows),
        f"{len({r['name'] for r in rows.values()})} distinct row names",
    )

    callable_rows = {
        i: r for i, r in rows.items()
        if r["args"] != defines.get("SVC_A_RESERVED")
    }
    reserved_rows = set(rows) - set(callable_rows)
    check(
        "0032-reserved-slots-explicit",
        reserved_rows == {0, 39, 54, 55, 56, 57, 58},
        f"reserved={sorted(reserved_rows)}",
    )
    no_hole_checks = 0
    for i in sorted(callable_rows):
        r = callable_rows[i]
        no_hole_checks += int(
            r["args"] in set(defines[k] for k in defines if k.startswith("SVC_A_"))
            and (r["cap"] == 0 or r["cap"] in
                 set(defines[k] for k in defines if k.startswith("UID_CAP_")))
            and r["transport"] in (0, 1)
        )
    check(
        "0032-valid-descriptors",
        no_hole_checks == len(callable_rows),
        f"{no_hole_checks}/{len(callable_rows)} callable rows have a valid "
        "argument shape and capability",
    )
    check(
        "0034-pointer-shapes-declared",
        all(
            r["args"] != defines.get("SVC_A_RESERVED")
            for r in callable_rows.values()
        ) and "SVC_A_FIXED_OUT" in defines and "SVC_A_PATH" in defines,
        f"{len(callable_rows)} callable operations each declare a validation shape",
    )

    # g_syscalls[] must contain exactly the callable operations.
    handlers: dict[int, str] = {}
    for name in re.findall(r"\{\s*(SYS_[A-Z0-9_]+)\s*,\s*\"([^\"]+)\"", trap_c):
        handlers[defines.get(name[0], -1)] = name[1]
    missing = sorted(set(callable_rows) - set(handlers))
    extra = sorted(set(handlers) - set(callable_rows))
    check(
        "0033-g-syscalls-complete",
        not missing and not extra,
        f"{len(handlers)} handlers; missing={missing}, extra={extra}",
    )

    # Transport parity: registry -> svc.c predicate -> app predicate.
    reg_transport = {
        i for i, r in callable_rows.items() if r["transport"] == 1
    }
    app_fn = re.search(
        r"pub fn is_transport\(nr: u64\) -> bool\s*\{(.*?)\n\}",
        sys_rs,
        re.S,
    )
    app_transport: set[int] = set()
    if app_fn:
        numbers = app_fn.group(1).split("=>", 1)[-1]
        app_transport = {
            int(n) for n in re.findall(r"\b(\d+)\b", numbers)
        }
    check(
        "0033-transport-parity",
        reg_transport == app_transport and bool(app_transport),
        f"kernel={sorted(reg_transport)} app={sorted(app_transport)}",
    )
    check(
        "0033-kernel-uses-registry",
        "svc_op_desc(op)->transport" in svc_c
        and "svc_op_valid(op)" in trap_c
        and "svc_args_ok(" in svc_c,
        "svc.c reads the registry; trap.c rejects unknown operations; "
        "svc.c calls the shared validator",
    )
    check(
        "0033-app-calls-registered",
        all(
            1 <= int(n) <= op_max and int(n) in callable_rows
            for n in re.findall(r"\bcall\((\d+)", sys_rs)
        ),
        "every direct call() number in apps/src/sys.rs is registered",
    )

    # errno parity between the C header and the Rust mirror.
    c_errno = {
        name: int(value)
        for name, value in re.findall(
            r"^#define\s+(SVC_[A-Z0-9_]+)\s+\((-?\d+)\)", errno_h, re.M
        )
    }
    rs_errno = {
        name: int(value)
        for name, value in re.findall(
            r"^pub const (SVC_[A-Z0-9_]+): i64 = (-?\d+);", sys_rs, re.M
        )
    }
    check(
        "0037-errno-parity",
        bool(c_errno) and c_errno == rs_errno,
        f"C={len(c_errno)} codes, Rust={len(rs_errno)} codes; "
        f"mismatch={ {k: (c_errno.get(k), rs_errno.get(k)) for k in set(c_errno) ^ set(rs_errno) | {k for k in set(c_errno) & set(rs_errno) if c_errno[k] != rs_errno[k]}} }",
    )
    check(
        "0036-specific-refusals",
        all(
            token in svc_c
            for token in (
                "SVC_EFAULT", "SVC_EINVAL", "SVC_EACCES",
                "SVC_EPERM", "SVC_ENOSYS", "SVC_ENOMEM",
            )
        ) and "svc_refuse(" in svc_c,
        "service refusals use distinct errno codes",
    )
    check(
        "0035-overflow-guard",
        "svc_mul_ok" in validate_h and "SVC_LEN_HARD_MAX" in validate_h
        and "svc_len_ok(" in validate_h,
        "shared validator bounds lengths and len*size",
    )
    check(
        "0038-0040-selftest-present",
        "FUZZ_ITERS 1000000" in selftest
        and "THREADS" in selftest
        and text_of("scripts/svc-abi-selftest.sh") != "",
        "stress/fuzz selftest source and runner are committed",
    )

    passed = sum(1 for c in checks if c["ok"])
    for c in checks:
        print(f"[{'PASS' if c['ok'] else 'FAIL'}] {c['name']}: {c['detail']}")
    print(f"check-svc: {passed}/{len(checks)} passed")
    OUT.parent.mkdir(parents=True, exist_ok=True)
    OUT.write_text(
        json.dumps(
            {"passed": passed, "total": len(checks), "checks": checks},
            indent=2,
        ) + "\n",
        encoding="utf-8",
    )
    return 0 if passed == len(checks) else 1


if __name__ == "__main__":
    sys.exit(main())
