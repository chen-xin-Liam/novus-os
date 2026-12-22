#!/usr/bin/env python3
"""Verify acceptance-checklist section 2.7.2 (process and thread calls).

The host self-test (scripts/proc-selftest.sh) covers the runtime behaviour
of the signal state machine. This gate checks the parts that are properties
of the source itself: that the process/thread operations are registered and
dispatched, that the fork/wait/exec/clone paths return the documented error
codes, and that the semantics the checklist claims are actually present in
the implementation.

Anything that is not implemented (vfork, uid/gid calls, process groups,
nice, affinity, sigsuspend, sigaltstack, prctl/ptrace, rlimits, TLS) is
deliberately not asserted here. Those items stay unchecked in the checklist.

Results are written to out/ci/proccalls-abi.json for evidence.
"""

from __future__ import annotations

import json
import re
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "out" / "ci" / "proccalls-abi.json"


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
    svc_c = text_of("kernel/svc.c")
    sched_c = text_of("kernel/sched.c")
    signal_c = text_of("kernel/signal.c")
    signal_h = text_of("kernel/signal.h")
    errno_h = text_of("kernel/errno.h")
    app_sys = text_of("apps/src/sys.rs")

    # 0144/0145/0146: fork is registered, clones the address space, copies
    # the descriptor table, gives the child rax=0, and returns the child pid
    # to the parent. A full table or a failed clone is an error, not a crash.
    for op in ("FORK", "WAIT", "WAITPID", "EXECVE", "CLONE", "KILL",
               "TGKILL", "SIGACTION", "SIGPROCMASK", "SIGPENDING",
               "GETPID", "EXIT", "YIELD"):
        check(
            f"0144-op-{op.lower()}",
            has(rf"^#define\s+SYS_{op}\s+\d+u\b", svc_h, re.M)
            and has(rf"\[SYS_{op}\]", svc_c),
            f"SYS_{op} defined and registered in g_svc_ops",
        )
    fork_fn = sched_c[sched_c.find("INT64 sched_fork("):
                      sched_c.find("/* waitpid(")]
    check("0144-fork-clone-space", has(r"vm_space_clone\s*\(&copy", fork_fn),
          "fork gives the child its own cloned address space")
    check("0144-fork-copy-fd", has(r"memcpy\(child->fd,\s*ptab->fd", fork_fn),
          "fork copies the program's descriptor table")
    check("0144-fork-child-rax-zero", has(r"saved->rax\s*=\s*0", fork_fn),
          "fork child resumes with rax=0")
    check("0144-fork-parent-gets-pid", has(r"return\s+\(INT64\)child->pid", fork_fn),
          "fork parent receives the child pid")
    check("0144-fork-failure", has(r"return\s+-1", fork_fn)
          and has(r"vm_space_free\s*\(&copy\)", fork_fn),
          "fork frees the partial clone and returns -1 on failure")

    # 0148/0149/0151: execve swaps the image, keeps the task slot (pid),
    # refuses a bad image with ENOEXEC, and clears inherited descriptors.
    exec_fn = sched_c[sched_c.find("int sched_exec_current("):
                      sched_c.find("UINT64 sched_init_pid(")]
    check("0149-execve-enoexec", has(r"return\s+-\(int\)SVC_ENOEXEC", exec_fn),
          "execve reports SVC_ENOEXEC for a bad image")
    check("0148-execve-keeps-slot", has(r"t->space\s*=\s*fresh", exec_fn)
          and has(r"t->cr3\s*=\s*fresh", exec_fn),
          "execve replaces the address space in the same task slot")
    check("0148-execve-clears-fd", has(r"memset\(ftab->fd,\s*0", exec_fn),
          "execve clears inherited descriptors (fd is NOT preserved)")
    check("0148-execve-resets-signals", has(r"signal_reset\s*\(&t->sig\)", exec_fn),
          "execve resets inherited signal dispositions")

    # 0152/0153/0154/0155/0156: exit status reaches the parent, waitpid
    # reaps, WNOHANG is non-blocking, and a missing child is SVC_ECHILD.
    wait_fn = sched_c[sched_c.find("INT64 sched_waitpid("):
                      sched_c.find("/* Start a thread inside")]
    check("0152-exit-status-to-parent", has(r"wait_exit_code\s*=\s*\(UINT32\)t->exit_code", sched_c),
          "report_exit writes the child's exit code for the parent")
    check("0153-task-reap", has(r"static void task_reap\(", sched_c)
          and has(r"vm_space_free", sched_c[sched_c.find("static void task_reap("):
                                            sched_c.find("static void task_reap(") + 3000]),
          "task_reap releases the exited task's address space")
    check("0154-waitpid-reaps", has(r"task_reap\(match\)", wait_fn),
          "waitpid reaps the collected child")
    check("0154-waitpid-status", has(r"user_copy\(parent->cr3,\s*status_ptr", wait_fn),
          "waitpid writes the exit status to the parent's pointer")
    check("0155-wnohang", has(r"options\s*&\s*SCHED_WNOHANG", wait_fn)
          and has(r"return\s+0", wait_fn),
          "waitpid returns 0 immediately for WNOHANG with no exited child")
    check("0156-echild", has(r"return\s+-\(INT64\)SVC_ECHILD", wait_fn),
          "waitpid returns SVC_ECHILD when the caller has no child")

    # 0164/0178/0179: yield and clone exist; a clone shares the address
    # space, rejects a kernel entry address, and refuses with SVC_EAGAIN
    # when the task table is full.
    clone_fn = sched_c[sched_c.find("INT64 sched_clone_thread("):
                       sched_c.find("INT64 sched_wait(")]
    check("0178-clone-shares-space", has(r"child->space\s*=\s*parent->space", clone_fn)
          and has(r"child->cr3\s*=\s*parent->cr3", clone_fn),
          "clone shares the caller's page table")
    check("0178-clone-entry-check", has(r"entry\s*>=\s*0x0000800000000000", clone_fn)
          and has(r"return\s+-\(INT64\)SVC_EFAULT", clone_fn),
          "clone refuses a kernel entry address with SVC_EFAULT")
    check("0179-clone-table-full", has(r"return\s+-\(INT64\)SVC_EAGAIN", clone_fn),
          "clone returns SVC_EAGAIN when the task table is full")
    check("0179-clone-thread-flag", has(r"child->is_thread\s*=\s*1", clone_fn),
          "clone starts a thread in the caller's address space")
    check("0164-yield", has(r"\[SYS_YIELD\]", svc_c)
          and has(r"SYS_YIELD\s+1u", svc_h),
          "sched_yield is registered as a transport operation")

    # 0166-0177: the signal calls are registered and the source guarantees
    # that SIGKILL/SIGSTOP cannot be caught or blocked, and SA_RESTART is a
    # defined disposition flag. Runtime delivery is covered by proc-selftest.
    sigact_fn = signal_c[signal_c.find("int signal_set_action("):
                         signal_c.find("int signal_set_mask(")]
    check("0177-sigkill-uncatchable",
          has(r"sig\s*==\s*SIGKILL\s*\|\|\s*sig\s*==\s*SIGSTOP", sigact_fn)
          and has(r"return\s+-1", sigact_fn),
          "signal_set_action refuses to install a handler for SIGKILL/SIGSTOP")
    sigmask_fn = signal_c[signal_c.find("int signal_set_mask("):
                          signal_c.find("UINT64 signal_pending_mask(")]
    check("0177-sigstop-unblockable",
          has(r"st->mask\s*&=\s*~\(\(1ULL\s*<<\s*SIGKILL\)\s*\|\s*\(1ULL\s*<<\s*SIGSTOP\)\)", sigmask_fn),
          "SIGKILL/SIGSTOP are stripped from the blocked mask")
    # SA_RESTART is a defined disposition flag. It is NOT wired into the
    # delivery path: item 0171 therefore stays unchecked in the checklist.
    check("0171-sa-restart-flag-defined", has(r"#define\s+SA_RESTART", signal_h),
          "SA_RESTART is a defined disposition flag (behaviour not claimed)")
    check("0176-nesting", has(r"in_handler", signal_h)
          and has(r"delivering", signal_h),
          "signal state tracks the in-handler signal for nested delivery")

    # Error codes used by the calls above must be part of the shared ABI.
    for code in ("SVC_ECHILD", "SVC_ENOEXEC", "SVC_EAGAIN", "SVC_EFAULT",
                 "SVC_EMFILE", "SVC_EPERM", "SVC_EINVAL"):
        check(f"errno-{code}", has(rf"#define\s+{code}\s+\(-\d+\)", errno_h),
              f"{code} is a shared SVC error code")

    # The app-side ABI exposes fork() and wait(); the richer signal/waitpid
    # wrappers are not present, so those items are not claimed as passed.
    for name in ("fork", "wait"):
        check(f"app-{name}", has(rf"pub fn {name}\(", app_sys),
              f"apps/src/sys.rs exposes {name}()")

    passed = sum(1 for c in checks if c["ok"])
    result = {
        "section": "2.7.2 process and thread calls",
        "passed": passed,
        "total": len(checks),
        "checks": checks,
    }
    OUT.parent.mkdir(parents=True, exist_ok=True)
    OUT.write_text(json.dumps(result, indent=2, ensure_ascii=False) + "\n",
                   encoding="utf-8")
    print(f"check-proccalls: {passed}/{len(checks)} checks passed; evidence {OUT}")
    return 0 if passed == len(checks) else 1


if __name__ == "__main__":
    raise SystemExit(main())
