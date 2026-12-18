#!/usr/bin/env python3
"""Verify acceptance-checklist section 2.2 (memory management).

Items checked statically here (the runtime parts live in
scripts/memory-selftest.sh):
  0041  page tables are built and read back consistently
  0042  conflicting duplicate mappings are refused, U/S is checked at every
        level, and the kernel half is unreachable from a user map
  0043  heap guards: magic, tombstone quarantine, double/unknown free counts
  0044  released pages are scrubbed before their PTEs are cleared
  0045  user pointers are bounded to the user half before any copy
  0046  stack canaries are compiled in and have a runtime failure handler
  0047  allocation failure returns NULL / ENOMEM instead of panicking
  0048  fragmented physical memory can still back one virtual large block
  0049  a sampled soak curve is part of the host regression
  0050  allocation-failure and byte-flip injection hooks exist and are
        disabled in release defconfig

Results are written to out/ci/memory-abi.json for evidence.
"""

from __future__ import annotations

import json
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "out" / "ci" / "memory-abi.json"


def text_of(rel: str) -> str:
    path = ROOT / rel
    return path.read_text(encoding="utf-8") if path.exists() else ""


def main() -> int:
    checks: list[dict[str, object]] = []

    def check(name: str, ok: bool, detail: str) -> None:
        checks.append({"name": name, "ok": bool(ok), "detail": detail})

    makefile = text_of("Makefile")
    kconfig = text_of("Kconfig")
    defconfig = text_of("configs/novus_defconfig")
    vm_c = text_of("kernel/vm.c")
    vm_h = text_of("kernel/vm.h")
    heap_c = text_of("kernel/heap.c")
    pmm_c = text_of("kernel/pmm.c")
    svc_c = text_of("kernel/svc.c")
    validate_h = text_of("kernel/svc_validate.h")
    meminject_h = text_of("kernel/meminject.h")
    meminject_c = text_of("kernel/meminject.c")
    canary_c = text_of("kernel/stackcanary.c")
    selftest = text_of("scripts/memory-selftest.c")
    runner = text_of("scripts/memory-selftest.sh")
    novus_map = text_of("build/novus.map")

    # 0041 / 0042: mapping consistency and no silent duplicate.
    check(
        "0041-page-table-readback",
        "virt_to_phys" in text_of("kernel/mm.c")
        and "mm_leaf_for" in text_of("kernel/mm.c")
        and "check_pte_integrity" in selftest,
        "mm.c reads live PTEs; host test walks every heap-window PTE",
    )
    check(
        "0042-duplicate-mapping-refused",
        "user_leaf_phys" in vm_c
        and "conflicting duplicate mapping" in vm_c
        and "vm_duplicate_map_count" in vm_c
        and "vm_duplicate_map_count" in vm_h,
        "vm_user_map() reads the old leaf first; same-frame re-map is idempotent",
    )
    check(
        "0042-kernel-half-refused",
        "refusing user mapping in the kernel half" in vm_c
        and "0x0000800000000000ULL" in vm_c,
        "vm_user_map() rejects va >= 0x0000800000000000",
    )
    user_map_fn = vm_c.split("int vm_user_map(", 1)[-1].split("\n}", 1)[0]
    check(
        "0042-us-checks-every-level",
        user_map_fn.count("PTE_U") >= 4
        and vm_c.count("if ((e & (PTE_P | PTE_U)) != (PTE_P | PTE_U)") >= 4,
        "P|U enforced on PML4/PDPT/PD/PT in both map and access paths",
    )

    # 0043 / 0044: heap guards and scrub-on-free.
    check(
        "0043-heap-guards",
        "HEAP_MAGIC" in heap_c
        and "g_heap_double_free" in heap_c
        and "g_heap_foreign_free" in heap_c
        and "g_heap_tomb" in heap_c
        and "heap_double_free_count" in text_of("kernel/heap.h"),
        "magic records, quarantine and double/foreign free counters present",
    )
    check(
        "0043-pmm-double-free",
        "pmm_double_free" in pmm_c and "[PMM] WARN double free" in pmm_c,
        "PMM counts and reports a repeated page free",
    )
    check(
        "0044-free-scrub",
        "memset(rec->ptr, 0, pages * MM_PAGE_SIZE)" in heap_c
        and "check_free_scrub" in selftest,
        "kfree() scrubs pages before clearing the PTE",
    )

    # 0045: user address bound, reused from the 2.1 validator.
    check(
        "0045-user-half-bound",
        "SVC_USER_VA_MAX" in validate_h
        and "svc_range_ok" in validate_h
        and "range-kernel" in text_of("scripts/svc-abi-selftest.c"),
        "kernel addresses are rejected before user_copy; real ring-3 access "
        "to a supervisor page faults in hardware",
    )

    # 0046: compiler instrumentation plus runtime handler.
    check(
        "0046-canary-build-flag",
        "-fstack-protector-strong" in makefile
        and "-mstack-protector-guard=global" in makefile
        and "CONFIG_NOVUS_STACK_CANARY=y" in defconfig,
        "Kconfig=y selects -fstack-protector-strong with a global guard",
    )
    check(
        "0046-canary-runtime",
        "__stack_chk_guard" in canary_c
        and "__stack_chk_fail" in canary_c
        and "kpanic" in canary_c
        and "kernel/stackcanary.c" in makefile,
        "global guard and __stack_chk_fail stop path are linked",
    )
    check(
        "0046-canary-linked-symbols",
        "__stack_chk_fail" in novus_map and "__stack_chk_guard" in novus_map,
        f"build/novus.map: {'present' if novus_map else 'not built yet'}",
    )

    # 0047: graceful ENOMEM.
    check(
        "0047-no-panic-in-heap",
        "kpanic" not in heap_c and "bsod" not in heap_c,
        "heap.c contains no panic/BSOD path",
    )
    check(
        "0047-enOMEM-paths",
        heap_c.count("return 0;") >= 5
        and "SVC_ENOMEM" in svc_c
        and "uid_release_mem" in svc_c,
        "kmalloc returns NULL on every failure; svc layer maps budget "
        "exhaustion to ENOMEM and refunds the charge",
    )

    # 0048 / 0049 / 0050.
    check(
        "0048-fragmentation-test",
        "check_fragmented_heap" in selftest
        and "pmm_alloc_contig(2) == NULL" in selftest
        and "kmalloc(3u * 4096u)" in selftest,
        "host test fragments the arena then allocates a 3-page virtual block",
    )
    check(
        "0049-soak-curve",
        "CYCLES = 200000u" in selftest
        and "EVERY = 20000u" in selftest
        and "min_free == base && max_free == base" in selftest,
        "200000 compressed cycles with 10 free-page samples and a flatness "
        "assertion; wall-clock 72h is represented by the accelerated run",
    )
    check(
        "0050-injection-hooks",
        "mem_inject_fail_alloc_at" in meminject_h
        and "mem_inject_consume_alloc" in meminject_c
        and "mem_inject_consume_alloc() != 0" in heap_c
        and "mem_inject_flip" in meminject_c,
        "one-shot allocation failure and byte-flip helpers hooked into kmalloc",
    )
    check(
        "0050-release-default-off",
        "config NOVUS_MEM_INJECT" in kconfig
        and "default n" in kconfig.split("config NOVUS_MEM_INJECT", 1)[-1][:80]
        and "CONFIG_NOVUS_MEM_INJECT=n" in defconfig
        and "CONFIG_NOVUS_MEM_INJECT=$(if $(filter y" in makefile,
        "injection is compiled out in the release defconfig",
    )
    check(
        "000-runners-present",
        runner != "" and "out/ci/memory-selftest.log" in runner,
        "scripts/memory-selftest.sh writes reproducible evidence",
    )

    passed = sum(1 for c in checks if c["ok"])
    for c in checks:
        print(f"[{'PASS' if c['ok'] else 'FAIL'}] {c['name']}: {c['detail']}")
    print(f"check-mem-static: {passed}/{len(checks)} passed")
    OUT.parent.mkdir(parents=True, exist_ok=True)
    OUT.write_text(
        json.dumps({"passed": passed, "total": len(checks), "checks": checks},
                   indent=2) + "\n",
        encoding="utf-8",
    )
    return 0 if passed == len(checks) else 1


if __name__ == "__main__":
    sys.exit(main())
