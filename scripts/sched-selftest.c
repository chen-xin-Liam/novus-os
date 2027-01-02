#include <stdio.h>
#include <stdlib.h>

/* mingw's <stdio.h> defines SYS_OPEN; kernel/svc.h uses the same name for the
 * open syscall number, and the scheduler includes it. The C library's macro
 * is not used here. */
#undef SYS_OPEN

#define IRQ_SAVE() 0u
#define IRQ_RESTORE(flags) ((void)(flags))
#define CONFIG_NOVUS_IRQ 1
#include "../kernel/sched.c"
#include "../kernel/workqueue.c"

static UINT64 fake_ns;
static UINT32 deliveries, irq_windows, frames, refreshes, violations;
static int in_irq;

int irqctx_active(void) { return in_irq; }
void irqctx_violation(const char *name) { (void)name; violations++; }
void irq_tick_account(void) { irq_windows++; }

void kputs(const char *text) { fputs(text, stdout); }

/* Stand-ins for the parts of the kernel the scheduler references but the host
 * harness does not model. Without them this test never linked, so it has never
 * run anywhere — it has been sitting in scripts/ dead since it was written.
 *
 * Every stub here is either a hardware write (LAPIC, CR3, TSS, GDT/IDT setup),
 * a bookkeeping call (counters, uid table, IPC stats) or a service hook that
 * the scheduler calls but sched_selftest() does not depend on. Anything that
 * would change the outcome of the self test is deliberately fatal. */
void kputs_hex(UINT64 v) { printf("%llx", (unsigned long long)v); }

typedef struct { unsigned char zero[64]; } sched_stub_res_t;

static sched_stub_res_t g_res_zero;
static UINT64 g_lapic_base;

void sched_enter(UINT64 frame) {
  (void)frame;
  fputs("[SCHED-TEST] sched_enter() reached on the host: first task never ran\n",
        stderr);
  exit(2);
}

void gdt_init(void) {}
void idt_init(void) {}
void tss_set_rsp0(UINT64 rsp0) { (void)rsp0; }
void vm_switch_cr3(UINT64 cr3) { (void)cr3; }
UINT64 mm_kernel_cr3(void) { return 0; }
UINT64 virt_to_phys(const void *v) { return (UINT64)(unsigned long long)v; }

UINT64 lapic_base(void) { return g_lapic_base; }
void lapic_write(UINT64 base, UINT32 offset, UINT32 value) {
  g_lapic_base = base;
  (void)offset;
  (void)value;
}
UINT32 lapic_timer_calibrate(UINT64 mmap, UINT64 size, UINT64 stride) {
  (void)mmap;
  (void)size;
  (void)stride;
  return 100000u;
}

UINT64 pmm_free_count(void) { return 4096u; }
UINT32 vm_space_pages(vm_space_t *sp) { (void)sp; return 0u; }
UINT32 vm_space_free(vm_space_t *sp) { (void)sp; return 0u; }
int vm_space_clone(vm_space_t *out, vm_space_t *source) {
  (void)out;
  (void)source;
  return -1;
}

int nuc_create_idle(void) { return -1; }
int apps_service_deferred(void) { return 0; }
void nd_demo_tick(void) { frames++; }
void bsod_hotkey_tick(void) {}
void power_shutdown_tick(void) {}
void power_button_poll(void) {}
void usb_housekeeping(void) {}
void usblog_flush(int force) { (void)force; }
void klog_store_service(int force) { (void)force; }
void serial_trickle_tick(void) {}
int serial_is_quiet(void) { return 0; }
void blkdev_idle_sweep(int irq_context) { (void)irq_context; }
int kpanic_raised(void) { return 0; }

void ipc_owner_exit(UINT64 pid) { (void)pid; }
int ipc_task_attach(UINT64 pid) { (void)pid; return 0; }
const ipc_stats_t *ipc_stats(void) { return (const ipc_stats_t *)&g_res_zero; }
void ipc_dump_ports(void) {}

uid_t uid_alloc(const char *name, UINT32 caps, UINT32 mem_pages_max) {
  (void)name;
  (void)caps;
  (void)mem_pages_max;
  return (uid_t)1;
}
void uid_release(uid_t uid) { (void)uid; }
void uid_bind_pid(uid_t uid, UINT64 pid) { (void)uid; (void)pid; }
const uid_res_t *uid_get(uid_t uid) {
  (void)uid;
  return (const uid_res_t *)&g_res_zero;
}

/* Referenced only by address (the IDT entry for the syscall gate). */
void syscall_entry(void) {}
UINT64 sys_kernel_rsp;

/* The tick tests drive a synthetic monotonic clock through the real
 * scheduler and work queue; filesystem and signal delivery stay inert. */
void signal_reset(signal_state_t *st) { (void)st; }
int  signal_deliver(signal_state_t *st, trap_frame_t *f, UINT64 cr3,
                    UINT32 *sig_out) {
  (void)st; (void)f; (void)cr3; (void)sig_out;
  return 0;
}
void crash_service(void) {}
int  crash_is_crash_signal(UINT32 sig) { (void)sig; return 0; }
void crash_capture_signal(const task_t *t, const trap_frame_t *f, UINT32 sig) {
  (void)t; (void)f; (void)sig;
}
UINT64 clock_monotonic_ns(void) { return fake_ns; }
int clock_refresh_realtime(void) { refreshes++; return 1; }
vfs_fs_t *vfs_root(void) { return NULL; }
UINT32 vfs_lookup_path(vfs_fs_t *fs, const char *path) {
  (void)fs; (void)path;
  return 0u;
}
int nuc_exec_image(const UINT8 *img, UINT64 size, const char *name,
                   vm_space_t *sp, UINT64 *entry, UINT64 *rsp) {
  (void)img; (void)size; (void)name; (void)sp; (void)entry; (void)rsp;
  return -1;
}
int user_copy(UINT64 cr3, UINT64 va, void *buf, UINT64 len, int to_user) {
  (void)cr3; (void)va; (void)buf; (void)len; (void)to_user;
  return -1;
}

static void tick(UINT64 delta) {
  fake_ns += delta;
  deliveries++;
  in_irq = 1;
  sched_tick();
  in_irq = 0;
}

#define CHECK(test) do { if (!(test)) { fprintf(stderr, "FAIL: %s", #test); return 1; } } while (0)

int main(void) {
  const UINT64 ns = CLOCK_TICK_NS;
  task_t *client = &g_tasks[0];
  task_t *worker = &g_tasks[1];
  task_t *sleeper = &g_tasks[2];

  sched_preempt_disable();
  sched_preempt_disable();
  CHECK(sched_switch_frame(1) == 1 && g_preempt_depth == 2u);
  sched_preempt_enable();
  sched_preempt_enable();
  CHECK(g_preempt_depth == 0u);
  CHECK(sched_selftest());
  /* Low-level tuning API: per-task class/slice, snapshot, global modes. */
  {
    task_t *t = &g_tasks[10];
    UINT32 prio = 0, cfg = 0, eff = 0, disp = 0, ticks = 0;

    memset(t, 0, sizeof(*t));
    t->pid = 777u;
    t->state = TASK_BLOCKED;
    t->sched_prio = TUNE_PRIO_NORMAL;
    t->slice = SCHED_SLICE_TICKS;
    t->dispatches = 3u;
    t->ticks = 9u;
    CHECK(sched_tune_apply(777u, TUNE_ID_PRIO, TUNE_PRIO_HIGH) == 0);
    CHECK(t->sched_prio == TUNE_PRIO_HIGH && t->slice == 8u);
    CHECK(sched_tune_apply(777u, TUNE_ID_SLICE, 7u) == 0);
    CHECK(t->slice_req == 7u && task_slice(t) == 7u);
    CHECK(sched_tune_info(777u, &prio, &cfg, &eff, &disp, &ticks) == 0);
    CHECK(prio == TUNE_PRIO_HIGH && cfg == 7u && eff == 7u &&
          disp == 3u && ticks == 9u);
    CHECK(sched_tune_apply(777u, TUNE_ID_SLICE, TUNE_SLICE_MAX + 1u) == -2);
    CHECK(sched_tune_apply(777u, TUNE_ID_PRIO, TUNE_PRIO_HIGH + 1u) == -2);
    CHECK(sched_tune_apply(778u, TUNE_ID_PRIO, TUNE_PRIO_HIGH) == -1);
    CHECK(sched_perf_set_mode(TUNE_MODE_LATENCY) == 0);
    CHECK(sched_perf_mode() == TUNE_MODE_LATENCY && sched_base_slice() == 2u);
    CHECK(sched_tune_apply(777u, TUNE_ID_SLICE, 0u) == 0);
    CHECK(task_slice(t) == 4u); /* HIGH at base 2 = 2 * 8 / 4 */
    CHECK(sched_perf_set_mode(TUNE_MODE_THROUGHPUT) == 0);
    CHECK(sched_base_slice() == 8u && task_slice(t) == 16u);
    CHECK(sched_perf_set_mode(99u) == -2);
    CHECK(sched_perf_mode() == TUNE_MODE_THROUGHPUT);
    CHECK(sched_tune_apply(0u, TUNE_ID_MODE, TUNE_MODE_BALANCED) == 0);
    CHECK(sched_base_slice() == SCHED_SLICE_TICKS);
    CHECK(sched_tune_apply(777u, TUNE_ID_RESET, 1u) == 0);
    CHECK(t->sched_prio == TUNE_PRIO_NORMAL && t->slice_req == 0u &&
          t->slice == SCHED_SLICE_TICKS);
    memset(t, 0, sizeof(*t));
    g_need_resched = 0;
  }
  struct vfs_fs mount = {0};
  sleeper->state = TASK_BLOCKED;
  sleeper->fd[3].used = 1;
  sleeper->fd[3].is_dir = 1;
  sleeper->fd[3].fs = &mount;
  sleeper->fd[3].ino = 17;
  CHECK(sched_fs_busy(&mount, 0) && sched_fs_busy(&mount, 17));
  CHECK(!sched_fs_busy(&mount, 18));
  sleeper->state = TASK_EXITED;
  CHECK(!sched_fs_busy(&mount, 0));
  sleeper->state = TASK_FREE;
  sleeper->fd[3].used = 0;
  workqueue_init();
  tick(0);
  tick(ns + 1);
  tick(ns - 1);
  CHECK(sched_ticks() == 3 && sched_lost_ticks() == 0);
  tick(2 * ns);
  CHECK(sched_ticks() == 5 && sched_lost_ticks() == 1);
  for (UINT32 i = 0; i < 10000; i++) {
    tick(ns + ns / 2);
  }
  CHECK(sched_ticks() == 15005 && sched_lost_ticks() == 5001);
  CHECK(!g_need_resched && !workqueue_pending() && !frames);

  client->pid = 1;
  g_current = client;
  client->state = TASK_RUNNING;
  in_irq = 1;
  sched_park(0, 1);
  CHECK(violations == 1 && client->state == TASK_RUNNING);
  in_irq = 0;
  sched_park(42, 500);
  g_current = NULL;
  tick(499 * ns);
  CHECK(client->state == TASK_BLOCKED);
  tick(ns);
  CHECK(client->state == TASK_READY && client->wait_err == IPC_ETIMEDOUT);
  CHECK(sched_ticks() == 15505 && sched_lost_ticks() == 5499);

  g_ticks = (UINT64)-2;
  g_current = client;
  sched_park(0, 2);
  CHECK(client->wait_deadline == 0 && client->wait_timed);
  g_current = sleeper;
  sleeper->pid = 3;
  sched_park(0, 0);
  g_current = NULL;
  tick(ns);
  CHECK(client->state == TASK_BLOCKED);
  tick(ns);
  CHECK(client->state == TASK_READY && sleeper->state == TASK_BLOCKED);

  g_sched_started = 1;
  worker->tick_worker = 1;
  worker->pid = 2;
  g_current = worker;
  sched_park(0, 1);
  g_current = client;
  client->state = TASK_RUNNING;
  client->slice = 4;
  g_need_resched = 0;
  tick(ns);
  CHECK(g_need_resched && worker->wait_err == IPC_ETIMEDOUT);
  CHECK(client->slice == 3 && sleeper->state == TASK_BLOCKED);
  for (UINT32 i = 0; i < 60; i++) {
    tick(ns);
  }
  CHECK(workqueue_pending() == 1 && workqueue_dropped() == 0);
  CHECK(!frames && !refreshes);
  client->state = TASK_READY;
  client->ready_tick = 0;
  CHECK(task_pick_next() == worker);
  g_current = worker;
  worker->state = TASK_RUNNING;
  CHECK(workqueue_run(8) == 1 && frames == 1 && refreshes == 1);
  sched_park(0, 1);
  CHECK(task_pick_next() == client);
  g_current = NULL;
  tick(40 * ns);
  CHECK(task_pick_next() == worker);
  g_current = worker;
  worker->state = TASK_RUNNING;
  worker->wait_err = 0;
  sched_park(0, 1); /* tick arrived between WORKRUN and SLEEP */
  CHECK(worker->state == TASK_RUNNING && worker->wait_err == IPC_ETIMEDOUT);
  CHECK(workqueue_run(8) == 1 && frames == 2 && refreshes == 2);
  CHECK(irq_windows == deliveries && violations == 1);

  /* Descriptors belong to the program, not to the thread that called open().
   * Before this, sched_clone_thread() memcpy'd the parent's table, so each
   * thread had its own descriptor namespace: a file opened in a worker was
   * invisible to the main thread, and close() in one thread left the others
   * holding a descriptor that no longer existed. */
  {
    trap_frame_t frame0;
    task_t *lead = &g_tasks[5];
    task_t *thr;
    task_t *thr2;
    struct vfs_fs fsx = {0};

    memset(&frame0, 0, sizeof(frame0));
    if (g_next_id == 0u) {
      g_next_id = 1u; /* pid 0 is the return value for "no task" */
    }
    memset(lead, 0, sizeof(*lead));
    lead->pid = 501u;
    lead->tid = 501u;
    lead->tgid = 501u;
    lead->state = TASK_RUNNING;
    lead->abi = TASK_ABI_NUC;
    lead->owns_space = 1;
    lead->fd[2].used = 1u;
    lead->fd[2].fs = &fsx;
    lead->fd[2].ino = 42u;
    lead->fd[2].description = 2u;
    lead->fd_state[2].refs = 1u;
    lead->fd_state[2].offset = 777u;
    g_current = lead;
    CHECK(sched_clone_thread(&frame0, 0x1000u, 0u, 0x2000u) != 0);
    thr = NULL;
    for (UINT32 i = 0; i < SCHED_MAX_TASKS; i++) {
      /* Found by "is a thread", not by fd_owner: the point of the test is to
       * prove the sharing exists, so it must not assume it. */
      if (g_tasks[i].is_thread && g_tasks[i].state != TASK_FREE) {
        thr = &g_tasks[i];
        break;
      }
    }
    g_current = NULL;
    CHECK(thr != NULL && thr != lead);
    CHECK(TASK_FD(thr)->fd[2].used && TASK_FD(thr)->fd[2].ino == 42u);
    CHECK(TASK_FD(thr)->fd_state[2].offset == 777u);
    /* The two cases a per-thread copy gets wrong: a descriptor the leader
     * opens *after* the thread started ... */
    lead->fd[4].used = 1u;
    lead->fd[4].ino = 99u;
    CHECK(TASK_FD(thr)->fd[4].used && TASK_FD(thr)->fd[4].ino == 99u);
    /* ... and one the thread opens, which the leader has to see ... */
    TASK_FD(thr)->fd[6].used = 1u;
    TASK_FD(thr)->fd[6].ino = 7u;
    CHECK(lead->fd[6].used && lead->fd[6].ino == 7u);
    /* ... and close() has to close it for both. */
    memset(&lead->fd[6], 0, sizeof(lead->fd[6]));
    CHECK(!TASK_FD(thr)->fd[6].used);
    CHECK(thr->fd_owner == lead && TASK_FD(thr) == lead);
    /* The owner exits while the thread runs: the table moves to the thread
     * instead of being cleared under it. */
    lead->state = TASK_EXITED;
    sched_fd_handoff(lead);
    CHECK(thr->fd_owner == NULL && TASK_FD(thr) == thr);
    CHECK(thr->fd[2].used && thr->fd[2].ino == 42u);
    CHECK(thr->fd_state[2].offset == 777u);
    /* A thread made from the new owner shares *its* table, not the old one. */
    g_current = thr;
    CHECK(sched_clone_thread(&frame0, 0x1000u, 0u, 0x2000u) != 0);
    thr2 = NULL;
    for (UINT32 i = 0; i < SCHED_MAX_TASKS; i++) {
      if (g_tasks[i].is_thread && g_tasks[i].state != TASK_FREE &&
          &g_tasks[i] != thr) {
        thr2 = &g_tasks[i];
        break;
      }
    }
    g_current = NULL;
    CHECK(thr2 != NULL && thr2 != thr);
    CHECK(TASK_FD(thr2) == thr && TASK_FD(thr2)->fd[2].ino == 42u);
    /* Give the slots back so nothing below sees them. */
    thr->state = TASK_FREE;
    thr2->state = TASK_FREE;
    lead->state = TASK_FREE;
    memset(lead, 0, sizeof(*lead));
    memset(thr, 0, sizeof(*thr));
    memset(thr2, 0, sizeof(*thr2));
  }
  puts("[SCHED] descriptors shared across threads, handed over on owner exit: PASS");
  puts("[SCHED] tick, lost intervals, timed waits and deferred work: PASS");
  return 0;
}
