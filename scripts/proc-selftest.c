/* Host regression for acceptance section 2.3: process and thread.
 *
 * The kernel's signal, work-queue and interrupt-context modules are linked
 * into this process with the hardware and scheduler parts stubbed out.
 * What is checked here is the bookkeeping that cannot be observed from a
 * screenshot: dispositions and masks, delivery into a trap frame, the
 * trampoline that returns from a handler, the work queue's refusal to run
 * in interrupt context, and the interrupt-context guard itself.
 *
 * Build/run: scripts/proc-selftest.sh
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* <stdio.h> declares SYS_OPEN on some hosts; kernel/svc.h uses that name
 * for the filesystem operation number. The C library macro is unused. */
#undef SYS_OPEN

/* cli/sti are ring-0 instructions. A host build substitutes them exactly
 * as the memory and AHCI self-tests do. */
#define IRQ_SAVE() 0ULL
#define IRQ_RESTORE(flags) ((void)(flags))

#include "../kernel/sched.h"
#include "../kernel/signal.h"
#include "../kernel/workqueue.h"
#include "../kernel/irqctx.h"

#include "../kernel/signal.c"
#include "../kernel/workqueue.c"
#include "../kernel/irqctx.c"

void kputs(const char *s) { (void)s; }
void kputs_hex(UINT64 v) { (void)v; }

/* The signal target. signal_raise() resolves a pid through the scheduler;
 * the rest of the scheduler is not linked here. */
static task_t          g_target;
static UINT8           g_user_stack[128];
static UINT32          checks;
static UINT32          failures;

#define CHECK(c) do { \
  checks++; \
  if (!(c)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); \
    failures++; \
  } \
} while (0)

task_t *sched_find_pid(UINT64 pid) {
  return (pid == g_target.pid) ? &g_target : NULL;
}

/* The handler's return address is written onto the task's own stack. The
 * host models that stack with a byte array and checks the bounds so an
 * out-of-range write fails the test instead of corrupting the process. */
int user_copy(UINT64 cr3, UINT64 va, void *buf, UINT64 len, int to_user) {
  UINT64 base = (UINT64)(UINTN)g_user_stack;

  (void)cr3;
  if (len == 0u) {
    return 0;
  }
  if (va < base || va + len > base + sizeof(g_user_stack)) {
    return -1;
  }
  if (to_user) {
    memcpy((void *)(UINTN)va, buf, (size_t)len);
  } else {
    memcpy(buf, (const void *)(UINTN)va, (size_t)len);
  }
  return 0;
}

/* A work item that counts its own calls. */
static UINT32 g_work_calls;
static void test_work(void *arg) {
  (void)arg;
  g_work_calls++;
}

static void test_signals(void) {
  signal_state_t st;
  trap_frame_t   frame;
  trap_frame_t   original;
  UINT32         sig = 0;
  UINT64         old_mask = 0;
  user_sigaction_t act;
  user_sigaction_t old;
  UINT64         trampoline;

  memset(&st, 0, sizeof(st));
  memset(&frame, 0, sizeof(frame));
  memset(&g_target, 0, sizeof(g_target));
  g_target.pid = 42u;

  /* A fresh task starts with the default disposition and nothing blocked
   * or pending. */
  signal_reset(&st);
  for (UINT32 i = 1u; i < NSIG; i++) {
    CHECK(st.handler[i] == SIG_DFL);
  }
  CHECK(st.mask == 0u);
  CHECK(st.pending == 0u);

  /* Install a handler. SIGKILL cannot be caught. */
  act.handler = 0x400100u;
  act.flags = 0u;
  act.mask = 0u;
  CHECK(signal_set_action(&st, SIGUSR1, act.handler, act.flags, act.mask,
                          &old) == 0);
  CHECK(old.handler == SIG_DFL);
  CHECK(st.handler[SIGUSR1] == 0x400100u);
  CHECK(signal_set_action(&st, SIGKILL, act.handler, 0u, 0u, NULL) == -1);
  CHECK(st.handler[SIGKILL] == SIG_DFL);
  /* The target the raises below resolve to needs the same disposition:
   * the standalone `st` above only checks the sigaction contract. */
  CHECK(signal_set_action(&g_target.sig, SIGUSR1, 0x400100u, 0u, 0u,
                          NULL) == 0);

  /* Masking: block, then unblock, then set exactly. SIGKILL and SIGSTOP
   * are never blockable. */
  CHECK(signal_set_mask(&st, SIG_BLOCK, 1ULL << SIGUSR2, &old_mask) == 0);
  CHECK(old_mask == 0u);
  CHECK((st.mask & (1ULL << SIGUSR2)) != 0u);
  CHECK(signal_set_mask(&st, SIG_UNBLOCK, 1ULL << SIGUSR2, NULL) == 0);
  CHECK((st.mask & (1ULL << SIGUSR2)) == 0u);
  CHECK(signal_set_mask(&st, SIG_SETMASK,
                        (1ULL << SIGKILL) | (1ULL << SIGSTOP), NULL) == 0);
  CHECK(st.mask == 0u);

  /* Raise at a process and at a thread. An unknown pid is refused. */
  CHECK(signal_raise(999u, 0u, SIGUSR1) == -1);
  CHECK(signal_raise(42u, 0u, SIGUSR1) == 0);
  CHECK((signal_pending_mask(&g_target.sig) & (1ULL << SIGUSR1)) != 0u);
  CHECK(signal_raise(42u, 42u, SIGUSR2) == 0);
  CHECK((signal_pending_mask(&g_target.sig) & (1ULL << SIGUSR2)) != 0u);

  /* A signal whose disposition is "ignore" is discarded at raise time. */
  CHECK(signal_set_action(&g_target.sig, SIGUSR2, SIG_IGN, 0u, 0u, NULL) == 0);
  CHECK(signal_raise(42u, 0u, SIGUSR2) == 0);
  CHECK((signal_pending_mask(&g_target.sig) & (1ULL << SIGUSR2)) == 0u);

  /* Delivery rewrites the frame so the handler runs first. The frame it
   * interrupted is kept, and the handler's return address is placed on
   * the task's own stack. */
  original.rip = 0x400010u;
  original.rsp = (UINT64)(UINTN)g_user_stack + sizeof(g_user_stack);
  original.rax = 7u;
  frame = original;
  CHECK(signal_deliver(&g_target.sig, &frame, 0u, &sig) == SIGNAL_DELIVER);
  CHECK(sig == SIGUSR1);
  CHECK(frame.rip == 0x400100u);
  CHECK(frame.rdi == (UINT64)SIGUSR1);
  CHECK(frame.rsp == original.rsp - 8u);
  memcpy(&trampoline, (const void *)(UINTN)frame.rsp, sizeof(trampoline));
  CHECK(trampoline == SIGTRAMP_ADDR);
  CHECK((signal_pending_mask(&g_target.sig) & (1ULL << SIGUSR1)) == 0u);

  /* The handler's `ret` faults on the unmapped trampoline address. The
   * fault handler recognises it and restores the interrupted frame. */
  frame.rip = SIGTRAMP_ADDR;
  frame.rsp = original.rsp;
  CHECK(signal_trampoline_fault(&g_target.sig, &frame, SIGTRAMP_ADDR) == 1);
  CHECK(frame.rip == 0x400010u);
  CHECK(frame.rax == 7u);
  CHECK(signal_trampoline_fault(&g_target.sig, &frame, SIGTRAMP_ADDR) == 0);

  /* A blockable signal that is masked stays pending. */
  CHECK(signal_set_mask(&g_target.sig, SIG_BLOCK, 1ULL << SIGUSR1, NULL) == 0);
  CHECK(signal_raise(42u, 0u, SIGUSR1) == 0);
  frame = original;
  sig = 0u;
  CHECK(signal_deliver(&g_target.sig, &frame, 0u, &sig) == SIGNAL_NONE);
  CHECK((signal_pending_mask(&g_target.sig) & (1ULL << SIGUSR1)) != 0u);
  CHECK(signal_set_mask(&g_target.sig, SIG_SETMASK, 0u, NULL) == 0);
  /* Consume the SIGUSR1 that just came out of the mask, so the next
   * delivery is the termination test and not another handler call. */
  frame = original;
  (void)signal_deliver(&g_target.sig, &frame, 0u, &sig);

  /* A signal whose default action ends the task is reported to the
   * scheduler rather than being silently dropped. */
  CHECK(signal_set_action(&g_target.sig, SIGTERM, SIG_DFL, 0u, 0u, NULL) == 0);
  CHECK(signal_raise(42u, 0u, SIGTERM) == 0);
  frame = original;
  sig = 0u;
  CHECK(signal_deliver(&g_target.sig, &frame, 0u, &sig) == SIGNAL_TERMINATE);
  CHECK(sig == SIGTERM);

  /* An out-of-range signal is never accepted. */
  CHECK(signal_set_action(&st, 0u, 0x1000u, 0u, 0u, NULL) == -1);
  CHECK(signal_set_action(&st, NSIG, 0x1000u, 0u, 0u, NULL) == -1);
  CHECK(signal_raise(42u, 0u, NSIG) == -1);

  /* The counters must agree with what the test actually did. */
  CHECK(signal_raised_count() >= 5u);
  CHECK(signal_delivered_count() >= 1u);
  CHECK(signal_terminated_count() >= 1u);
}

static void test_workqueue(void) {
  workqueue_init();
  g_work_calls = 0u;

  CHECK(workqueue_pending() == 0u);
  CHECK(workqueue_push(test_work, NULL, "one") == 0);
  CHECK(workqueue_push(test_work, NULL, "two") == 0);
  CHECK(workqueue_pending() == 2u);
  CHECK(workqueue_peak() == 2u);

  /* An interrupt handler must not drain the queue: the work items may
   * block, and blocking in interrupt context is what this queue exists
   * to prevent. */
  irqctx_enter();
  CHECK(irqctx_active() == 1);
  CHECK(workqueue_run(WORKQUEUE_MAX) == 0u);
  CHECK(workqueue_pending() == 2u);
  CHECK(irqctx_violations() == 1u);
  irqctx_leave();

  /* In task context the items run, in FIFO order, exactly once. */
  CHECK(workqueue_run(1u) == 1u);
  CHECK(g_work_calls == 1u);
  CHECK(workqueue_pending() == 1u);
  CHECK(workqueue_run(WORKQUEUE_MAX) == 1u);
  CHECK(g_work_calls == 2u);
  CHECK(workqueue_pending() == 0u);
  CHECK(workqueue_ran() == 2u);
  CHECK(workqueue_run(WORKQUEUE_MAX) == 0u);

  /* A NULL item is refused; a full queue drops and counts rather than
   * overwriting a queued item. */
  CHECK(workqueue_push(NULL, NULL, "bad") == -1);
  for (UINT32 i = 0; i < WORKQUEUE_MAX; i++) {
    CHECK(workqueue_push(test_work, NULL, "fill") == 0);
  }
  CHECK(workqueue_pending() == WORKQUEUE_MAX);
  CHECK(workqueue_push(test_work, NULL, "overflow") == -1);
  CHECK(workqueue_dropped() == 1u);
  CHECK(workqueue_pending() == WORKQUEUE_MAX);
  CHECK(workqueue_purge() == WORKQUEUE_MAX);
  CHECK(workqueue_pending() == 0u);

  /* Nested interrupt context is counted correctly. */
  irqctx_reset();
  irqctx_enter();
  irqctx_enter();
  CHECK(irqctx_depth() == 2u);
  irqctx_leave();
  CHECK(irqctx_active() == 1);
  irqctx_leave();
  CHECK(irqctx_active() == 0);
}

/* Section 2.7.2 (process/thread calls): signal-call semantics that the
 * section 2.3 test above does not cover - sigaction flag round-trip,
 * SIGSTOP's uncatchable/unblockable rule, and nested delivery. */
static void test_proccalls_signals(void) {
  signal_state_t   st;
  trap_frame_t     frame;
  trap_frame_t     original;
  UINT32           sig = 0;
  user_sigaction_t act;
  user_sigaction_t old;

  memset(&st, 0, sizeof(st));
  memset(&frame, 0, sizeof(frame));
  memset(&original, 0, sizeof(original));
  original.rip = 0x400010u;
  original.rsp = (UINT64)(UINTN)g_user_stack + sizeof(g_user_stack);
  signal_reset(&st);

  /* 0170/0171: sigaction stores and queries the flags/mask, including
   * SA_RESTART. This is flag bookkeeping only; SA_RESTART is not wired
   * into interrupted service calls, so no behaviour is claimed here. */
  act.handler = 0x400200u;
  act.flags = SA_RESTART;
  act.mask = 1ULL << SIGUSR2;
  CHECK(signal_set_action(&st, SIGUSR1, act.handler, act.flags, act.mask,
                          NULL) == 0);
  CHECK(signal_set_action(&st, SIGUSR1, 0u, 0u, 0u, &old) == 0);
  CHECK(old.flags == SA_RESTART);
  CHECK(old.mask == (1ULL << SIGUSR2));

  /* 0177: SIGSTOP cannot be caught or blocked, like SIGKILL. */
  CHECK(signal_set_action(&st, SIGSTOP, 0x400200u, 0u, 0u, NULL) == -1);
  CHECK(st.handler[SIGSTOP] == SIG_DFL);
  CHECK(signal_set_mask(&st, SIG_SETMASK, 1ULL << SIGSTOP, NULL) == 0);
  CHECK((st.mask & (1ULL << SIGSTOP)) == 0u);

  /* 0176: while a handler runs, a signal blocked by the saved mask stays
   * pending instead of being delivered a second time. After the handler
   * returns through the trampoline the mask is restored and it delivers. */
  signal_set_mask(&st, SIG_SETMASK, 1ULL << SIGUSR2, NULL);
  CHECK(signal_set_action(&st, SIGUSR1, 0x400200u, 0u, 0u, NULL) == 0);
  CHECK(signal_set_action(&st, SIGUSR2, 0x400300u, 0u, 0u, NULL) == 0);
  st.pending |= 1ULL << SIGUSR1;
  frame = original;
  CHECK(signal_deliver(&st, &frame, 0u, &sig) == SIGNAL_DELIVER);
  CHECK(st.in_handler == 1u);
  st.pending |= 1ULL << SIGUSR2;
  frame = original;
  CHECK(signal_deliver(&st, &frame, 0u, &sig) == SIGNAL_NONE);
  CHECK((st.pending & (1ULL << SIGUSR2)) != 0u);
  frame.rip = SIGTRAMP_ADDR;
  frame.rsp = original.rsp;
  CHECK(signal_trampoline_fault(&st, &frame, SIGTRAMP_ADDR) == 1);
  CHECK(st.in_handler == 0u);
  /* The mask in force before the handler is restored, so SIGUSR2 is still
   * blocked and stays pending. sigprocmask unblocks it and it delivers. */
  frame = original;
  sig = 0u;
  CHECK(signal_deliver(&st, &frame, 0u, &sig) == SIGNAL_NONE);
  CHECK((st.pending & (1ULL << SIGUSR2)) != 0u);
  CHECK(signal_set_mask(&st, SIG_UNBLOCK, 1ULL << SIGUSR2, NULL) == 0);
  frame = original;
  sig = 0u;
  CHECK(signal_deliver(&st, &frame, 0u, &sig) == SIGNAL_DELIVER);
  CHECK(sig == SIGUSR2);
}

int main(void) {
  signal_init();
  test_signals();
  test_proccalls_signals();
  test_workqueue();
  printf("proc-selftest: %u checks, %u failures\n", checks, failures);
  return failures == 0u ? 0 : 1;
}
