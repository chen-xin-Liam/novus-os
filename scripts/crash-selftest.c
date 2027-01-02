/* Host regression for the user crash capture + signal/exception handling
 * feature (batch 711): synchronous fault delivery, fault info retention,
 * crash ring/stats/pending handoff, log formatting and work-queue retry.
 *
 * Links kernel/signal.c and kernel/crash.c with the scheduler, user copy,
 * work queue and klog stubbed out. Build/run: scripts/crash-selftest.sh
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#undef SYS_OPEN

#define IRQ_SAVE() 0ULL
#define IRQ_RESTORE(flags) ((void)(flags))

#include "../kernel/sched.h"
#include "../kernel/signal.h"
#include "../kernel/crash.h"
#include "../kernel/klog.h"
#include "../kernel/workqueue.h"

#include "../kernel/signal.c"
#include "../kernel/crash.c"

static UINT32 g_checks;
static UINT32 g_failures;

#define CHECK(c) do { \
  g_checks++; \
  if (!(c)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); \
    g_failures++; \
  } \
} while (0)

static task_t g_target;
static UINT8  g_user_stack[128];

void kputs(const char *s) { (void)s; }
void kputs_hex(UINT64 v) { (void)v; }

task_t *sched_find_pid(UINT64 pid) {
  return (pid == g_target.pid) ? &g_target : NULL;
}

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

static UINT64 g_ticks = 1234u;
UINT64 sched_ticks(void) { return g_ticks; }

static UINT32 g_klog_calls;
static char   g_klog_last[96];
void klog_emit(klog_level_t level, const char *message) {
  (void)level;
  g_klog_calls++;
  snprintf(g_klog_last, sizeof(g_klog_last), "%s", message ? message : "");
}

/* Work queue stub: remember the pushed callback and return a configurable
 * failure so the retry path can be driven synchronously. */
static work_fn_t g_work_fn;
static void     *g_work_arg;
static UINT32    g_work_pushes;
static int       g_work_fail;

int workqueue_push(work_fn_t fn, void *arg, const char *name) {
  (void)name;
  g_work_pushes++;
  if (g_work_fail != 0) {
    return -1;
  }
  g_work_fn = fn;
  g_work_arg = arg;
  return 0;
}

static UINT32 g_store_calls;
void crash_store_flush(void) {
  g_store_calls++;
}

static void reset_stubs(void) {
  g_work_fn = NULL;
  g_work_arg = NULL;
  g_work_pushes = 0;
  g_work_fail = 0;
  g_store_calls = 0;
  g_klog_calls = 0;
  g_klog_last[0] = '\0';
  memset(&g_target, 0, sizeof(g_target));
  memset(g_user_stack, 0, sizeof(g_user_stack));
}

static void test_fault_delivery(void) {
  signal_state_t st;
  trap_frame_t frame, orig;
  UINT64 rsp = (UINT64)(UINTN)&g_user_stack[64];
  UINT64 trampoline = 0;

  reset_stubs();
  signal_reset(&st);
  memset(&frame, 0, sizeof(frame));
  frame.rip = 0x400010u;
  frame.rsp = rsp;
  frame.rdi = 0x1111u;
  frame.rax = 0x9999u;
  orig = frame;

  CHECK(signal_set_action(&st, SIGSEGV, 0x401234u, 0u, 0u, NULL) == 0);
  signal_note_fault(&st, SIGSEGV, 14u, 6u, 0xDEADBEEFu, 1, orig.rip);
  CHECK(st.fault.valid == 1u);
  CHECK(st.fault.signo == SIGSEGV);
  CHECK(st.fault.vector == 14u);
  CHECK(st.fault.errcode == 6u);
  CHECK(st.fault.cr2 == 0xDEADBEEFu);
  CHECK(st.fault.rip == orig.rip);

  /* Handler receives SIGSEGV in RDI, uses the task's stack, and the
   * interrupted frame is saved for the trampoline return. */
  CHECK(signal_deliver_fault(&st, &frame, 0u, SIGSEGV) == SIGNAL_DELIVER);
  CHECK(frame.rip == 0x401234u);
  CHECK(frame.rdi == SIGSEGV);
  CHECK(frame.rax == 0u);
  CHECK(frame.rsp == rsp - 8u);
  CHECK(st.in_handler == 1u);
  CHECK(st.saved_valid == 1u);
  CHECK(st.delivering == SIGSEGV);
  CHECK((st.mask & (1ULL << SIGSEGV)) != 0u);
  CHECK(st.saved.rip == orig.rip);
  CHECK(st.saved.rsp == orig.rsp);
  memcpy(&trampoline, (void *)(UINTN)(rsp - 8u), sizeof(trampoline));
  CHECK(trampoline == SIGTRAMP_ADDR);

  /* A second synchronous fault inside the handler is fatal: the single
   * saved frame must not be overwritten and the fault must not recurse. */
  {
    trap_frame_t inside = frame;
    UINT32 old_mask = 0u; (void)old_mask;
    UINT64 old_saved_rip = st.saved.rip;
    CHECK(signal_deliver_fault(&st, &inside, 0u, SIGSEGV) == SIGNAL_TERMINATE);
    CHECK(inside.rip == frame.rip);
    CHECK(st.saved.rip == old_saved_rip);
  }

  /* Returning through the trampoline restores the interrupted frame. */
  frame.rsp = rsp;
  CHECK(signal_trampoline_fault(&st, &frame, SIGTRAMP_ADDR) == 1);
  CHECK(frame.rip == orig.rip);
  CHECK(frame.rdi == orig.rdi);
  CHECK(frame.rax == orig.rax);
  CHECK(frame.rsp == rsp);
  CHECK(st.in_handler == 0u);
  CHECK(st.saved_valid == 0u);
  CHECK(st.mask == 0u);
  /* Non-trampoline faults and a second trampoline fault are not caught. */
  CHECK(signal_trampoline_fault(&st, &frame, 0x1234u) == 0);
  CHECK(signal_trampoline_fault(&st, &frame, SIGTRAMP_ADDR) == 0);

  /* Default, ignored, blocked, nested and bad-sig faults terminate. */
  signal_reset(&st);
  frame = orig;
  CHECK(signal_deliver_fault(&st, &frame, 0u, SIGSEGV) == SIGNAL_TERMINATE);
  CHECK(frame.rip == orig.rip);
  CHECK(signal_set_action(&st, SIGSEGV, SIG_IGN, 0u, 0u, NULL) == 0);
  CHECK(signal_deliver_fault(&st, &frame, 0u, SIGSEGV) == SIGNAL_TERMINATE);
  signal_reset(&st);
  CHECK(signal_set_action(&st, SIGSEGV, 0x401234u, 0u, 0u, NULL) == 0);
  CHECK(signal_set_mask(&st, SIG_BLOCK, 1ULL << SIGSEGV, NULL) == 0);
  CHECK(signal_deliver_fault(&st, &frame, 0u, SIGSEGV) == SIGNAL_TERMINATE);
  CHECK(frame.rip == orig.rip);
  signal_reset(&st);
  CHECK(signal_set_action(&st, SIGSEGV, 0x401234u, 0u, 0u, NULL) == 0);
  CHECK(signal_deliver_fault(&st, &frame, 0u, 0u) == SIGNAL_TERMINATE);
  CHECK(signal_deliver_fault(&st, &frame, 0u, NSIG) == SIGNAL_TERMINATE);
  CHECK(signal_deliver_fault(NULL, &frame, 0u, SIGSEGV) == SIGNAL_TERMINATE);

  /* Bad user stack: the handler frame is rolled back cleanly. */
  signal_reset(&st);
  CHECK(signal_set_action(&st, SIGSEGV, 0x401234u, 0u, 0u, NULL) == 0);
  frame = orig;
  frame.rsp = 0x10u; /* outside g_user_stack */
  CHECK(signal_deliver_fault(&st, &frame, 0u, SIGSEGV) == SIGNAL_TERMINATE);
  CHECK(st.in_handler == 0u);
  CHECK(st.saved_valid == 0u);
  CHECK(st.mask == 0u);
  CHECK(st.delivering == 0u);
  CHECK(frame.rip == orig.rip);

  /* SA_NODEFER keeps the signal unmasked while its handler runs. */
  signal_reset(&st);
  CHECK(signal_set_action(&st, SIGSEGV, 0x401234u, SA_NODEFER, 0u, NULL) == 0);
  frame = orig;
  CHECK(signal_deliver_fault(&st, &frame, 0u, SIGSEGV) == SIGNAL_DELIVER);
  CHECK((st.mask & (1ULL << SIGSEGV)) == 0u);
  signal_reset(&st);

  /* While a synchronous-fault handler frame is active, another catchable
   * pending signal stays pending (the saved frame is not clobbered); an
   * uncatchable termination signal still kills the task. */
  CHECK(signal_set_action(&st, SIGSEGV, 0x401234u, 0u, 0u, NULL) == 0);
  CHECK(signal_set_action(&st, SIGUSR1, 0x402000u, 0u, 0u, NULL) == 0);
  frame = orig;
  CHECK(signal_deliver_fault(&st, &frame, 0u, SIGSEGV) == SIGNAL_DELIVER);
  st.pending |= (1ULL << SIGUSR1);
  {
    trap_frame_t nested = frame;
    CHECK(signal_deliver(&st, &nested, 0u, NULL) == SIGNAL_NONE);
    CHECK((st.pending & (1ULL << SIGUSR1)) != 0u);
    CHECK(nested.rip == frame.rip); /* still the SIGSEGV handler */
    CHECK(st.saved.rip == orig.rip);
    CHECK(st.saved_valid == 1u);
  }
  st.pending |= (1ULL << SIGKILL);
  {
    trap_frame_t nested = frame;
    CHECK(signal_deliver(&st, &nested, 0u, NULL) == SIGNAL_TERMINATE);
  }
}

static void test_crash_signal_classification(void) {
  CHECK(crash_is_crash_signal(SIGQUIT) == 1);
  CHECK(crash_is_crash_signal(SIGILL) == 1);
  CHECK(crash_is_crash_signal(SIGTRAP) == 1);
  CHECK(crash_is_crash_signal(SIGABRT) == 1);
  CHECK(crash_is_crash_signal(SIGBUS) == 1);
  CHECK(crash_is_crash_signal(SIGFPE) == 1);
  CHECK(crash_is_crash_signal(SIGSEGV) == 1);
  CHECK(crash_is_crash_signal(SIGHUP) == 0);
  CHECK(crash_is_crash_signal(SIGINT) == 0);
  CHECK(crash_is_crash_signal(SIGKILL) == 0);
  CHECK(crash_is_crash_signal(SIGUSR1) == 0);
  CHECK(crash_is_crash_signal(SIGTERM) == 0);
  CHECK(crash_is_crash_signal(SIGCHLD) == 0);
  CHECK(strcmp(crash_signal_name(SIGSEGV), "SIGSEGV") == 0);
  CHECK(strcmp(crash_signal_name(SIGABRT), "SIGABRT") == 0);
  CHECK(strcmp(crash_signal_name(99u), "UNKNOWN") == 0);
  CHECK(strcmp(crash_vector_name(14u), "#PF page fault") == 0);
  CHECK(strcmp(crash_vector_name(13u), "#GP general protection") == 0);
  CHECK(strcmp(crash_vector_name(255u), "CPU exception") == 0);
}

static void init_task_frame(task_t *t, trap_frame_t *f, const char *name) {
  memset(t, 0, sizeof(*t));
  memset(f, 0, sizeof(*f));
  snprintf(t->name, sizeof(t->name), "%s", name);
  t->pid = 42u;
  t->tid = 43u;
  t->ppid = 1u;
  t->uid = 0u;
  f->rip = 0x401234u;
  f->rsp = 0x700000u;
  f->rflags = 0x202u;
  f->rax = 0x111u; f->rbx = 0x222u; f->rcx = 0x333u; f->rdx = 0x444u;
  f->rsi = 0x555u; f->rdi = 0x666u; f->rbp = 0x777u;
  f->r8 = 0x888u; f->r9 = 0x999u; f->r10 = 0xaaau; f->r11 = 0xbbbu;
  f->r12 = 0xcccu; f->r13 = 0xdddu; f->r14 = 0xeeeu; f->r15 = 0xfffu;
}

static void test_path_format(void) {
  char p[CRASH_PATH_MAX];
  char tiny[8];

  CHECK(crash_format_path(1u, p, sizeof(p)) > 0);
  CHECK(strcmp(p, "/Novus/logs/crash/crash-000001.log") == 0);
  CHECK(crash_format_path(1234567u, p, sizeof(p)) > 0);
  CHECK(strcmp(p, "/Novus/logs/crash/crash-1234567.log") == 0);
  CHECK(crash_format_path(1u, tiny, sizeof(tiny)) == 0);
  CHECK(tiny[0] == '\0');
  CHECK(crash_format_path(1u, NULL, sizeof(p)) == 0);
  CHECK(crash_format_path(1u, p, 0u) == 0);
}

static void test_capture_and_format(void) {
  task_t t;
  trap_frame_t f;
  crash_record_t rec, got;
  crash_stats_t st;
  char log[CRASH_LOG_CAP];
  char small[64];
  UINT32 len;

  reset_stubs();
  crash_init();
  init_task_frame(&t, &f, "demo");
  g_ticks = 500u;

  /* Empty ring queries fail cleanly. */
  CHECK(crash_last(&rec) == -1);
  CHECK(crash_get(0u, &rec) == -1);
  CHECK(crash_get(0u, NULL) == -1);
  crash_stats(&st);
  CHECK(st.version == 1u);
  CHECK(st.count == 0u);
  CHECK(st.ring_count == 0u);
  CHECK(st.log_ok_count == 0u);
  CHECK(st.last_seq == 0u);
  CHECK(st.dropped == 0u);
  CHECK(crash_take_pending(&rec) == 0);
  CHECK(crash_has_pending() == 0);

  crash_capture_exception(&t, &f, SIGSEGV, 14u, 6u, 0xCAFEBABEu, 1);
  CHECK(g_work_pushes == 1);
  CHECK(g_work_fn != NULL);
  CHECK(g_klog_calls == 1);
  CHECK(strstr(g_klog_last, "[CRASH]") != NULL);
  CHECK(crash_last(&rec) == 0);
  CHECK(rec.seq == 1u);
  CHECK(rec.uptime_ms == 5000u);
  CHECK(rec.magic == CRASH_RECORD_MAGIC);
  CHECK(rec.version == CRASH_RECORD_VERSION);
  CHECK(rec.kind == CRASH_KIND_EXCEPTION);
  CHECK(rec.signal == SIGSEGV);
  CHECK(rec.vector == 14u);
  CHECK(rec.errcode == 6u);
  CHECK(rec.cr2 == 0xCAFEBABEu);
  CHECK(rec.pid == 42u);
  CHECK(rec.tid == 43u);
  CHECK(rec.ppid == 1u);
  CHECK(rec.uid == 0u);
  CHECK(strcmp(rec.name, "demo") == 0);
  CHECK(strcmp(rec.log_path, "/Novus/logs/crash/crash-000001.log") == 0);
  CHECK(rec.log_state == CRASH_LOG_PENDING);
  CHECK(rec.log_bytes == 0u);
  CHECK(rec.rip == f.rip && rec.rsp == f.rsp && rec.rflags == f.rflags);
  CHECK(rec.rax == f.rax && rec.rbx == f.rbx && rec.rcx == f.rcx);
  CHECK(rec.rdx == f.rdx && rec.rsi == f.rsi && rec.rdi == f.rdi);
  CHECK(rec.rbp == f.rbp && rec.r8 == f.r8 && rec.r9 == f.r9);
  CHECK(rec.r10 == f.r10 && rec.r11 == f.r11 && rec.r12 == f.r12);
  CHECK(rec.r13 == f.r13 && rec.r14 == f.r14 && rec.r15 == f.r15);

  /* A second crash while a work item is already queued does not push
   * another item; the worker drains all pending records. */
  crash_capture_signal(&t, &f, SIGABRT);
  CHECK(g_work_pushes == 1);
  CHECK(crash_last(&got) == 0);
  CHECK(got.seq == 2u);
  CHECK(got.kind == CRASH_KIND_SIGNAL);
  CHECK(got.signal == SIGABRT);
  CHECK(got.vector == 0u && got.errcode == 0u && got.cr2 == 0u);
  CHECK(strcmp(got.log_path, "/Novus/logs/crash/crash-000002.log") == 0);

  crash_stats(&st);
  CHECK(st.count == 2u);
  CHECK(st.ring_count == 2u);
  CHECK(st.log_ok_count == 0u);
  CHECK(st.last_seq == 2u);
  CHECK(st.last_signal == SIGABRT);
  CHECK(st.last_pid == 42u);
  CHECK(st.last_log_state == CRASH_LOG_PENDING);
  CHECK(st.last_log_bytes == 0u);
  CHECK(st.dropped == 0u);

  /* Pending handoff, including out-of-order marking by sequence number. */
  CHECK(crash_has_pending() == 1);
  CHECK(crash_take_pending(&got) == 1);
  CHECK(got.seq == 1u);
  crash_mark_log(1u, CRASH_LOG_WRITTEN, 777u);
  CHECK(crash_last(&rec) == 0 && rec.seq == 2u);
  CHECK(crash_take_pending(&got) == 1);
  CHECK(got.seq == 2u);
  crash_mark_log(2u, CRASH_LOG_FAILED, 999u);
  CHECK(crash_take_pending(&got) == 0);
  CHECK(crash_has_pending() == 0);
  CHECK(crash_last(&rec) == 0);
  CHECK(rec.log_state == CRASH_LOG_FAILED);
  CHECK(rec.log_bytes == 0u);
  CHECK(crash_get(1u, &got) == 0);
  CHECK(got.seq == 1u && got.log_state == CRASH_LOG_WRITTEN && got.log_bytes == 777u);
  CHECK(crash_get(2u, &got) == -1);
  crash_stats(&st);
  CHECK(st.log_ok_count == 1u);
  CHECK(st.last_log_state == CRASH_LOG_FAILED);
  CHECK(st.last_log_bytes == 0u);

  /* Unknown mark is ignored; NULL stats is ignored. */
  crash_mark_log(99u, CRASH_LOG_WRITTEN, 1u);
  crash_mark_log(0u, CRASH_LOG_WRITTEN, 1u);
  crash_stats(NULL);

  /* Run the queued callback: it clears the queued flag and invokes the
   * store flush once. */
  g_work_fn(g_work_arg);
  CHECK(g_store_calls == 1);
  crash_capture_exception(&t, &f, SIGFPE, 0u, 0u, 0u, 0);
  CHECK(g_work_pushes == 2);

  /* Log formatting contains the human-readable core and register dump. */
  len = crash_format_log(&rec, log, sizeof(log));
  CHECK(len > 0u);
  CHECK(strstr(log, "Novus OS crash report") != NULL);
  CHECK(strstr(log, "Process: name=demo pid=42 tid=43 ppid=1 uid=0") != NULL);
  CHECK(strstr(log, "Fatal signal: SIGABRT (6)") != NULL);
  CHECK(strstr(log, "Raised by signal delivery") != NULL);
  CHECK(strstr(log, "RIP=0x0000000000401234") != NULL);
  CHECK(strstr(log, "RSP=0x0000000000700000") != NULL);
  CHECK(strstr(log, "RAX=0x0000000000000111") != NULL);
  CHECK(strstr(log, "R15=0x0000000000000FFF") != NULL);
  CHECK(strstr(log, "Log file: /Novus/logs/crash/crash-000002.log") != NULL);
  CHECK(strstr(log, "no physical memory dump") != NULL);

  /* Exception formatting includes vector, errcode and fault address. */
  CHECK(crash_get(2u, &got) == 0 && got.seq == 1u);
  len = crash_format_log(&got, log, sizeof(log));
  CHECK(len > 0u);
  CHECK(strstr(log, "user exception") != NULL);
  CHECK(strstr(log, "vector=14 (#PF page fault)") != NULL);
  CHECK(strstr(log, "errcode=0x0000000000000006") != NULL);
  CHECK(strstr(log, "CR2): 0x00000000CAFEBABE") != NULL);

  /* Too small a buffer fails without writing a partial record. */
  CHECK(crash_format_log(&rec, small, sizeof(small)) == 0u);
  CHECK(small[0] == '\0');
  CHECK(crash_format_log(NULL, log, sizeof(log)) == 0u);
  CHECK(crash_format_log(&rec, NULL, sizeof(log)) == 0u);
  CHECK(crash_format_log(&rec, log, 0u) == 0u);
}

static void test_retry_and_workqueue(void) {
  task_t t;
  trap_frame_t f;
  crash_record_t rec;

  reset_stubs();
  crash_init();
  init_task_frame(&t, &f, "retry");

  /* A full work queue refuses the push: capture still succeeds and the
   * retry flag makes crash_service() push once later. */
  g_work_fail = 1;
  crash_capture_exception(&t, &f, SIGSEGV, 14u, 4u, 0u, 1);
  CHECK(g_work_pushes == 1);
  CHECK(g_work_fn == NULL);
  CHECK(crash_has_pending() == 1);

  g_work_fail = 0;
  crash_service();
  CHECK(g_work_pushes == 2);
  CHECK(g_work_fn != NULL);
  /* While queued, crash_service() must not enqueue a duplicate. */
  crash_service();
  CHECK(g_work_pushes == 2);

  /* Running the item clears the queued flag; once the stub store marks the
   * record written, a stale retry state must not enqueue anything. */
  g_work_fn(NULL);
  CHECK(g_store_calls == 1);
  CHECK(crash_last(&rec) == 0);
  crash_mark_log(rec.seq, CRASH_LOG_WRITTEN, 10u);
  crash_service();
  CHECK(g_work_pushes == 2);
}

static void test_ring_wrap_and_query(void) {
  task_t t;
  trap_frame_t f;
  crash_record_t rec;
  crash_stats_t st;
  char log[CRASH_LOG_CAP];

  reset_stubs();
  crash_init();
  init_task_frame(&t, &f, "wrap");
  for (UINT32 i = 0u; i < 9u; i++) {
    t.pid = 100u + i;
    f.rip = 0x400000u + i * 16u;
    crash_capture_exception(&t, &f, SIGILL, 6u, 0u, 0u, 0);
  }
  crash_stats(&st);
  CHECK(st.count == 9u);
  CHECK(st.ring_count == 8u);
  CHECK(st.dropped == 1u);
  CHECK(st.last_seq == 9u);
  CHECK(st.last_pid == 108u);
  CHECK(crash_last(&rec) == 0 && rec.seq == 9u);
  CHECK(crash_get(7u, &rec) == 0);
  CHECK(rec.seq == 2u);
  CHECK(rec.pid == 101u);
  CHECK(crash_get(8u, &rec) == -1);
  CHECK(crash_get(0u, &rec) == 0 && rec.seq == 9u && rec.signal == SIGILL);
  CHECK(crash_take_pending(&rec) == 1 && rec.seq == 2u);

  /* Handoff after wrap starts from the oldest retained record. */
  crash_mark_log(2u, CRASH_LOG_WRITTEN, 10u);
  CHECK(crash_take_pending(&rec) == 1 && rec.seq == 3u);

  /* Names with control bytes / no NUL are sanitized and terminated. */
  reset_stubs();
  crash_init();
  memset(t.name, 'A', sizeof(t.name)); /* not NUL-terminated */
  t.name[0] = (char)0x01;
  t.name[1] = '\t';
  crash_capture_signal(&t, &f, SIGABRT);
  CHECK(crash_last(&rec) == 0);
  CHECK(rec.name[CRASH_NAME_MAX - 1u] == '\0');
  CHECK(rec.name[0] == '?');
  CHECK(rec.name[1] == '?');
  CHECK(rec.name[2] == 'A');

  /* NULL task/frame capture does not dereference them. */
  reset_stubs();
  crash_init();
  crash_capture_exception(NULL, NULL, SIGSEGV, 14u, 0u, 0u, 0);
  CHECK(crash_last(&rec) == 0);
  CHECK(strcmp(rec.name, "unknown") == 0);
  CHECK(rec.seq == 1u);
  CHECK(crash_format_log(&rec, log, sizeof(log)) > 0u);

  /* Logging line budget is capped at 8 events, independent of the ring. */
  reset_stubs();
  crash_init();
  for (UINT32 i = 0u; i < 12u; i++) {
    crash_capture_signal(&t, &f, SIGABRT);
  }
  CHECK(g_klog_calls == 8u);
}

static void test_signal_raise_and_deliver(void) {
  signal_state_t *st;
  trap_frame_t f;
  UINT32 sig_out = 0u;

  reset_stubs();
  g_target.pid = 42u;
  st = &g_target.sig;
  signal_reset(st);
  memset(&f, 0, sizeof(f));
  CHECK(signal_raise(42u, 0u, SIGSEGV) == 0);
  CHECK(signal_deliver(st, &f, 0u, &sig_out) == SIGNAL_TERMINATE);
  CHECK(sig_out == SIGSEGV);
  CHECK(signal_pending_mask(st) == 0u);

  /* Catching SIGABRT through a normal sigaction still works unchanged. */
  signal_reset(st);
  CHECK(signal_set_action(st, SIGABRT, 0x402000u, 0u, 0u, NULL) == 0);
  CHECK(crash_is_crash_signal(SIGABRT) == 1);
  CHECK(signal_raise(42u, 0u, SIGABRT) == 0);
  memset(&f, 0, sizeof(f));
  f.rsp = (UINT64)(UINTN)&g_user_stack[64];
  CHECK(signal_deliver(st, &f, 0u, &sig_out) == SIGNAL_DELIVER);
  CHECK(f.rip == 0x402000u && f.rdi == SIGABRT);
}

int main(void) {
  test_fault_delivery();
  test_crash_signal_classification();
  test_path_format();
  test_capture_and_format();
  test_retry_and_workqueue();
  test_ring_wrap_and_query();
  test_signal_raise_and_deliver();
  printf("[CRASH-TEST] %u checks, %u failures\n", g_checks, g_failures);
  return g_failures == 0u ? 0 : 1;
}
