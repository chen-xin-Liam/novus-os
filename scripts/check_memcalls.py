#!/usr/bin/env python3
"""Verify acceptance-checklist section 2.7.3 (memory calls).

This gate checks the properties that are visible in source and already
exercised by host self-tests. It deliberately does NOT claim the many POSIX
memory calls Novus does not implement (brk, madvise, mlock, mremap, mincore,
shm*, demand paging, SIGSEGV delivery, stack auto-grow). Those items stay
unchecked in the checklist.

Results are written to out/ci/memcalls-abi.json for evidence.
"""

from __future__ import annotations

import json
import re
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "out" / "ci" / "memcalls-abi.json"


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
    vm_c = text_of("kernel/vm.c")
    heap_c = text_of("kernel/heap.c")
    svc_c = text_of("kernel/svc.c")
    sched_c = text_of("kernel/sched.c")
    mem_test = text_of("scripts/memory-selftest.c")

    # 0187: anonymous mmap is registered and maps zeroed pages. Allocation is
    # eager at map time (pmm_alloc_page + memset), so no demand fault is
    # claimed; item 0187 is [~], not [x].
    check("0187-mmap-op", has(r"#define\s+SYS_MMAP\s+64u", svc_h)
          and has(r"\{SYS_MMAP,\s*\"mmap\",\s*sys_mmap\}", trap_c),
          "SYS_MMAP is registered and dispatched to sys_mmap")
    check("0187-munmap-op", has(r"#define\s+SYS_MUNMAP\s+65u", svc_h)
          and has(r"\{SYS_MUNMAP,\s*\"munmap\",\s*sys_munmap\}", trap_c),
          "SYS_MUNMAP is registered and dispatched to sys_munmap")
    anon_fn = vm_c[vm_c.find("INT64 vm_anon_map("):vm_c.find("int vm_anon_unmap(")]
    check("0187-anon-zeroed", has(r"memset\(phys_to_virt\(phys\),\s*0,\s*4096\)", anon_fn),
          "vm_anon_map zeroes every page at map time")
    check("0187-anon-eager", has(r"pmm_alloc_page\(\)", anon_fn)
          and has(r"vm_user_map\(sp,\s*va", anon_fn),
          "vm_anon_map allocates and maps eagerly (no first-touch demand fault)")

    # 0188: a ring-3 page fault is handled without a kernel crash - the task
    # is terminated. No demand fill and no SIGSEGV delivery are implemented,
    # so item 0188 is [~] with that gap spelled out.
    check("0188-user-fault-contained",
          has(r"if \(\(f->cs & 3u\) == 3u\)", trap_c)
          and has(r"sched_exit_current\(-1\)", trap_c),
          "a user-mode fault terminates only the task, not the kernel")
    check("0188-no-demand-fill",
          not has(r"pmm_alloc_page\(\)", trap_c[trap_c.find("static void trap_exception"):
                                               trap_c.find("UINT64 trap_dispatch")]),
          "the fault path performs no demand-page allocation")

    # 0189: vm_space_clone copies pages so a child's write cannot touch the
    # parent's page. This is eager full-copy isolation, not copy-on-write;
    # item 0189 is [~] and 0190 stays unchecked.
    check("0189-fork-isolation", has(r"vm_space_clone\(&copy", sched_c)
          and has(r"memcpy\(phys_to_virt\(\(UINT64\)\(UINTN\)page\)", vm_c),
          "fork clones the address space as a full page copy (isolated writes)")
    check("0189-host-isolation-test",
          has(r"peer != phys\[0\]", mem_test)
          and has(r"vm_space_clone\(&copy", mem_test),
          "host self-test verifies child write does not alter the parent page")

    # 0202: allocation failure returns NULL / SVC_ENOMEM, never panics.
    check("0202-kmalloc-zero-on-fail", has(r"if \(size == 0\)[\s\S]{0,80}return 0", heap_c)
          and has(r"return 0", heap_c)
          and not has(r"kpanic|bsod", heap_c),
          "kmalloc returns 0 on failure and the heap has no panic path")
    check("0202-svc-enOMEM", has(r"svc_refuse\([^;]*SVC_ENOMEM", svc_c),
          "the svc layer refuses budget exhaustion with SVC_ENOMEM")
    check("0202-injection-test", has(r"mem_inject_fail_alloc_at", mem_test),
          "host self-test injects allocation failure and checks graceful return")

    # 0203: zero-byte allocation is defined and consistent (NULL).
    check("0203-zero-alloc-source", has(r"if \(size == 0\)[\s\S]{0,40}return 0", heap_c),
          "kmalloc(0) returns NULL by an explicit early branch")
    check("0203-zero-alloc-test", has(r"kmalloc\(0\) == NULL", mem_test),
          "host self-test asserts kmalloc(0) == NULL")

    passed = sum(1 for c in checks if c["ok"])
    result = {
        "section": "2.7.3 memory calls",
        "passed": passed,
        "total": len(checks),
        "checks": checks,
    }
    OUT.parent.mkdir(parents=True, exist_ok=True)
    OUT.write_text(json.dumps(result, indent=2, ensure_ascii=False) + "\n",
                   encoding="utf-8")
    print(f"check-memcalls: {passed}/{len(checks)} checks passed; evidence {OUT}")
    return 0 if passed == len(checks) else 1


if __name__ == "__main__":
    raise SystemExit(main())
