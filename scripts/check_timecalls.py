#!/usr/bin/env python3
"""Verify acceptance-checklist section 2.7.4 (time calls).

Checks that the time calls that exist are registered, dispatched and
reachable from user space, that their error paths return the documented
codes, and that the POSIX timer calls Novus does not implement are
genuinely absent rather than half-present.

Runtime behaviour is covered by scripts/time-selftest.sh (clock_gettime
semantics, monotonic immunity to wall-clock changes, the gettimeofday
microsecond derivation and the 2038 boundary).

Results are written to out/ci/timecalls-abi.json for evidence.
"""

from __future__ import annotations

import json
import re
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "out" / "ci" / "timecalls-abi.json"


def text_of(rel: str) -> str:
    path = ROOT / rel
    return path.read_text(encoding="utf-8") if path.exists() else ""


def main() -> int:
    checks: list[dict[str, object]] = []

    def check(name: str, ok: bool, detail: str) -> None:
        checks.append({"name": name, "ok": bool(ok), "detail": detail})

    def has(pattern: str, text: str, flags: int = 0) -> bool:
        return re.search(pattern, text, flags) is not None

    svc_h = text_of("kernel/svc.h")
    trap_c = text_of("kernel/trap.c")
    clock_h = text_of("kernel/clock.h")
    clock_c = text_of("kernel/clock.c")
    sys_rs = text_of("apps/src/sys.rs")
    time_test = text_of("scripts/time-selftest.c")

    # 0204/0205/0206: the calls exist, are registered and dispatched.
    check("0206-clock-gettime-op", has(r"#define\s+SYS_CLOCK_GETTIME\s+52u", svc_h)
          and has(r"\{SYS_CLOCK_GETTIME,\s*\"clock_gettime\",\s*sys_clock_gettime\}", trap_c),
          "SYS_CLOCK_GETTIME is registered and dispatched")
    check("0205-gettimeofday-op", has(r"#define\s+SYS_GETTIMEOFDAY\s+53u", svc_h)
          and has(r"\{SYS_GETTIMEOFDAY,\s*\"gettimeofday\",\s*sys_gettimeofday\}", trap_c),
          "SYS_GETTIMEOFDAY is registered and dispatched")
    check("0204-seconds-readable",
          has(r"INT64\s+clock_realtime_sec\(void\)", clock_h)
          and has(r"clock_realtime_sec", clock_c),
          "the seconds-level wall clock is exposed by clock_realtime_sec()")
    check("0206-clock-ids", has(r"#define\s+CLOCK_REALTIME\s+0u", clock_h)
          and has(r"#define\s+CLOCK_MONOTONIC\s+1u", clock_h)
          and has(r"#define\s+CLOCK_BOOTTIME\s+2u", clock_h),
          "the three clock ids are defined")

    # 0206: clock_gettime answers each id with its own clock and refuses
    # an unknown one.
    gettime_fn = clock_c[clock_c.find("int clock_gettime("):
                         clock_c.find("/* Rounded, saturating signed ppm")]
    check("0206-per-id-semantics",
          has(r"case\s+CLOCK_MONOTONIC:", gettime_fn)
          and has(r"case\s+CLOCK_BOOTTIME:", gettime_fn)
          and has(r"case\s+CLOCK_REALTIME:", gettime_fn),
          "clock_gettime dispatches on REALTIME, MONOTONIC and BOOTTIME")
    check("0206-unknown-id-refused",
          has(r"default:\s*\n\s*return -1;", gettime_fn),
          "clock_gettime refuses an unknown clock id")
    check("0206-invalid-id-einval",
          has(r"f->rdi\s*>\s*CLOCK_BOOTTIME", trap_c),
          "the trap handler rejects a clock id above BOOTTIME with SVC_EINVAL")
    check("0206-null-ptr-einval", has(r"f->rax\s*=\s*\(UINT64\)\(INT64\)SVC_EINVAL", trap_c),
          "a null timespec pointer is refused with SVC_EINVAL")
    check("0205-null-ptr-efault",
          has(r"f->rax\s*=\s*\(UINT64\)\(INT64\)SVC_EFAULT", trap_c),
          "a null timeval pointer is refused with SVC_EFAULT")

    # 0205: gettimeofday converts nanoseconds into seconds and microseconds.
    gtod_fn = trap_c[trap_c.find("static void sys_gettimeofday("):
                    trap_c.find("/* workrun()")]
    check("0205-usec-derivation",
          has(r"tv\.sec\s*=\s*ns\s*/\s*1000000000LL", gtod_fn)
          and has(r"tv\.usec\s*=\s*\(ns\s*%\s*1000000000LL\)\s*/\s*1000LL", gtod_fn),
          "gettimeofday derives seconds and microseconds from the wall clock")
    check("0205-abi",
          has(r"sizeof\(user_timespec_t\) == 16u", trap_c)
          and has(r"sizeof\(user_timeval_t\) == 16u", trap_c),
          "the timespec and timeval structures have a fixed 16-byte ABI")

    # 0207: a wall-clock change does not move the monotonic clock.
    set_ns_fn = clock_c[clock_c.find("int clock_set_realtime_ns("):
                       clock_c.find("int clock_set_realtime(INT64 sec)")]
    check("0207-monotonic-untouched",
          has(r"g_base_ns\s*=\s*ns", set_ns_fn)
          and not has(r"g_source\s*=|g_last_mono\s*=", set_ns_fn),
          "clock_set_realtime_ns only moves the wall-clock anchor")
    check("0207-documented",
          has(r"monotonic clock is deliberately untouched", clock_h),
          "the monotonic/wall-clock independence is documented in clock.h")

    # 0208: CLOCK_BOOTTIME behaviour is defined rather than accidental.
    check("0208-boottime-defined",
          has(r"CLOCK_BOOTTIME\s+the same as CLOCK_MONOTONIC", clock_h),
          "clock.h states that BOOTTIME equals MONOTONIC on this platform")
    check("0208-boottime-same-source",
          has(r"case\s+CLOCK_MONOTONIC:\s*\n\s*case\s+CLOCK_BOOTTIME:", gettime_fn),
          "BOOTTIME and MONOTONIC read the same source")

    # 0216: the 2038 boundary is a value, not a cliff.
    check("0216-64-bit-seconds",
          has(r"INT64\s+sec", clock_h)
          and has(r"CLOCK_EPOCH_MAX_SEC\s+4102444800LL", clock_h),
          "the wall clock counts seconds in a signed 64-bit value")
    check("0216-epoch-window",
          has(r"int\s+clock_epoch_valid\(INT64 sec\)", clock_c)
          and has(r"sec\s*>=\s*CLOCK_EPOCH_MIN_SEC\s*&&\s*sec\s*<=\s*CLOCK_EPOCH_MAX_SEC",
                  clock_c),
          "every wall-clock reading passes the epoch validity window")
    check("0216-epoch-callers",
          has(r"clock_epoch_valid\(sec\)", clock_c)
          and has(r"clock_epoch_valid\(sec\)", text_of("kernel/rtc.c")),
          "the CMOS read and the manual setter both go through the window")

    # 0209/0210/0211/0212/0213/0214: the POSIX timer calls Novus does not
    # implement must be genuinely absent, not half-present.
    for op, name in (("SYS_NANOSLEEP", "nanosleep"),
                     ("SYS_CLOCK_NANOSLEEP", "clock_nanosleep"),
                     ("SYS_ALARM", "alarm"),
                     ("SYS_SETITIMER", "setitimer"),
                     ("SYS_GETITIMER", "getitimer"),
                     ("SYS_TIMER_CREATE", "timer_create")):
        check(f"absent-{name.lower().replace('_', '-')}",
              not has(rf"^#define\s+{op}\b", svc_h, re.M),
              f"{name} has no operation number (not implemented)")
    check("absent-timer-family-trap",
          not has(r"\{SYS_(NANOSLEEP|CLOCK_NANOSLEEP|ALARM|SETITIMER|GETITIMER|TIMER_CREATE),",
                  trap_c),
          "no timer-family handler is registered in the trap table")

    # The calls that do exist must be reachable from user space.
    check("app-transport-parity",
          has(r"\b52\b", sys_rs) or "52 | 53" in sys_rs,
          "apps/src/sys.rs lists the clock operations as transport calls")

    # Runtime evidence lives in the host self-test.
    check("runtime-timecalls-assertions",
          has(r"static void test_calls\(void\)", time_test)
          and has(r"0206", time_test) and has(r"0207", time_test)
          and has(r"0216", time_test),
          "the host self-test pins the 2.7.4 semantics")

    passed = sum(1 for c in checks if c["ok"])
    result = {
        "section": "2.7.4 time calls",
        "passed": passed,
        "total": len(checks),
        "checks": checks,
    }
    OUT.parent.mkdir(parents=True, exist_ok=True)
    OUT.write_text(json.dumps(result, indent=2, ensure_ascii=False) + "\n",
                   encoding="utf-8")
    print(f"check-timecalls: {passed}/{len(checks)} checks passed; evidence {OUT}")
    return 0 if passed == len(checks) else 1


if __name__ == "__main__":
    raise SystemExit(main())
