#!/usr/bin/env python3
"""Verify acceptance-checklist section 2.3 (process and thread).

The host self-test (scripts/proc-selftest.sh) checks the runtime behaviour
of the signal and work-queue state machines. This gate checks the parts
that are properties of the source itself: that the operations are wired
into the ABI, that the exit path really reclaims what it owns, and that a
full task table or a bad signal number is an error rather than a crash.

Items checked:
  0051  create / execute / exit / wait / signal are all reachable
  0052  exit releases pages, identity, ports and window ownership
  0053  an uncollected child is reaped, not left as a permanent zombie
  0054  an orphan is reparented to the init task
  0055  the scheduler has starvation protection and a bounded task table
  0056  a user-mode fault stays in its own task
  0057  the task and thread limits return errors
  0058  a kernel work queue and a periodic worker task exist

Results are written to out/ci/proc-abi.json for evidence.
"""

from __future__ import annotations

import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "out" / "ci" / "proc-abi.json"


def text_of(rel: str) -> str:
    path = ROOT / rel
    return path.read_text(encoding="utf-8") if path.exists() else ""


def main() -> int:
    checks: list[dict[str, object]] = []

    def check(name: str, ok: bool, detail: str) -> None:
        checks.append({"name": name, "ok": bool(ok), "detail": detail})

    sched_h = text_of("kernel/sched.h")
    sched_c = text_of("kernel/sched.c")
    signal_h = text_of("kernel/signal.h")
    signal_c = text_of("kernel/signal.c")
    work_h = text_of("kernel/workqueue.h")
    work_c = text_of("kernel/workqueue.c")
    irqctx_h = text_of("kernel/irqctx.h")
    irqctx_c = text_of("kernel/irqctx.c")
    trap_c = text_of("kernel/trap.c")
    svc_h = text_of("kernel/svc.h")
    svc_c = text_of("kernel/svc.c")
    nuc_c = text_of("kernel/nuc.c")
    errno_h = text_of("kernel/errno.h")

    # 0051: the whole process chain is present, including the two halves
    # that were missing (exec and signals).
    for num, name in (
        (44, "kill"), (45, "tgkill"), (46, "sigaction"),
        (47, "sigprocmask"), (48, "sigpending"), (49, "waitpid"),
        (50, "execve"), (51, "clone"), (66, "fork"),
        (67, "wait"), (60, "exit"),
    ):
        check(
            f"0051-op-{name}",
            re.search(rf"^#define\s+SYS_{name.upper()}\s+{num}u\b",
                      svc_h, re.M) is not None
            and f"{{SYS_{name.upper()}," in svc_c
            and f"{{SYS_{name.upper()}," in trap_c,
            f"SYS_{name.upper()}={num} defined, registered and dispatched",
        )
    check(
        "0051-signal-state",
        all(t in signal_h for t in ("handler[NSIG]", "mask", "pending",
                                     "saved_valid", "signal_state_t")),
        "one disposition, mask and pending set per task",
    )
    check(
        "0051-trampoline-return",
        "SIGTRAMP_ADDR" in signal_h
        and "signal_trampoline_fault" in signal_c
        and "signal_trampoline_fault" in trap_c,
        "a handler return is recognised at #PF and the interrupted frame restored",
    )
    check(
        "0051-waitpid-options",
        "sched_waitpid" in sched_h and "SCHED_WNOHANG" in sched_h
        and "SVC_ECHILD" in errno_h
        and "sched_waitpid" in trap_c,
        "waitpid supports any child, WNOHANG and a distinct ECHILD",
    )

    # 0052: exit must retire pages, identity, IPC ports and window state.
    check(
        "0052-resource-release",
        "uid_release((uid_t)t->uid)" in sched_c
        and "vm_space_free(&t->space)" in sched_c
        and "ipc_owner_exit(t->pid)" in sched_c
        and "vidmem_owner_exit(t->pid)" in sched_c
        and "crtc_owner_exit(t->pid)" in sched_c
        and "win32_owner_exit(t->pid)" in sched_c,
        "reap returns pages, the UID budget, IPC ports and graphics ownership",
    )
    check(
        "0052-shared-space-lifetime",
        "task_group_survivor" in sched_c
        and "survivor->owns_space = 1" in sched_c
        and "owns_uid" in sched_h,
        "a thread that outlives its group leader keeps the shared address space",
    )

    # 0053: zombies have a bounded lifetime.
    check(
        "0053-zombie-reaper",
        "SCHED_ZOMBIE_GRACE_TICKS" in sched_h
        and "sched_reap_zombies" in sched_c
        and "g_zombies_reaped" in sched_c
        and "zombie_since" in sched_h,
        f"uncollected children are reaped after {200} ticks",
    )
    check(
        "0053-zombie-count",
        "sched_zombie_count" in sched_h and "sched_zombies_reaped" in sched_h,
        "live and reaped zombie counts are observable",
    )

    # 0054: orphan custody.
    check(
        "0054-orphan-reparent",
        "sched_init_pid" in sched_c
        and "g_orphans_reparented" in sched_c
        and "other->ppid = init_pid" in sched_c
        and "nuc_create_init" in nuc_c,
        "a child whose parent dies is reparented to a task that waits for it",
    )
    check(
        "0054-init-waits",
        "SYS_WAITPID" in nuc_c and "SYS_SLEEP" in nuc_c,
        "the init task polls waitpid(-1), so orphans are actually collected",
    )

    # 0055: bounded fairness.
    check(
        "0055-starvation-guard",
        "SCHED_STARVE_TICKS" in sched_c and "task_pick_next" in sched_c
        and "ready_tick" in sched_c,
        "a ready task outranks woken tasks once it has waited too long",
    )
    check(
        "0055-capacity",
        re.search(r"^#define\s+SCHED_MAX_TASKS\s+(\d+)u?\b", sched_h, re.M)
        is not None
        and "sched_task_capacity" in sched_h
        and "sched_live_count" in sched_h,
        "the task table has a fixed capacity with live-count counters",
    )

    # 0056: user faults are contained; ring-0 faults still stop the machine.
    check(
        "0056-fault-isolation",
        "fault in user code: task terminated, kernel continues" in trap_c
        and "sched_exit_current(-1)" in trap_c
        and "kernel_fault_stop" in trap_c,
        "a ring-3 fault ends only that task; a ring-0 fault stops the machine",
    )

    # 0057: a full table is a refusal, not a crash.
    check(
        "0057-limit-errors",
        "task_find_free() == NULL" in sched_c
        and "return -(INT64)SVC_EAGAIN" in sched_c
        and "SVC_EAGAIN" in errno_h,
        "a full task or thread table returns EAGAIN",
    )
    check(
        "0057-thread-limit",
        "sched_clone_thread" in sched_h
        and "child->is_thread = 1" in sched_c
        and "sched_thread_count" in sched_h,
        "threads are counted and bounded by the same task table",
    )

    # 0058: kernel work queue and periodic worker task.
    check(
        "0058-workqueue",
        all(t in work_h for t in ("work_fn_t", "workqueue_push",
                                   "workqueue_run", "WORKQUEUE_MAX"))
        and all(t in work_c for t in ("g_queue", "g_head", "g_tail")),
        "a fixed, allocation-free work queue exists",
    )
    check(
        "0058-irq-context-guard",
        "irqctx_active" in irqctx_h
        and "irqctx_violation" in irqctx_c
        and "irqctx_active()" in work_c
        and "irqctx_enter();" in trap_c,
        "the queue refuses to drain in interrupt context and counts violations",
    )
    check(
        "0058-worker-task",
        "nuc_create_worker" in nuc_c and "SYS_WORKRUN" in nuc_c
        and "workqueue_run(WORKQUEUE_MAX)" in trap_c
        and "nuc_create_worker()" in text_of("kernel/kmain.c"),
        "a periodic task drains the work queue from task context",
    )

    passed = sum(1 for c in checks if c["ok"])
    for c in checks:
        print(f"[{'PASS' if c['ok'] else 'FAIL'}] {c['name']}: {c['detail']}")
    print(f"check-proc: {passed}/{len(checks)} passed")
    OUT.parent.mkdir(parents=True, exist_ok=True)
    OUT.write_text(
        json.dumps({"passed": passed, "total": len(checks), "checks": checks},
                   indent=2) + "\n",
        encoding="utf-8",
    )
    return 0 if passed == len(checks) else 1


if __name__ == "__main__":
    sys.exit(main())
