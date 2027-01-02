/**
 * Novus OS - round-robin scheduler over ring-3 tasks (M4).
 *
 * The switch is the trap return path (see sched.h). What lives here is the
 * bookkeeping around it: the task table, the kernel stacks, the frames
 * that start a task, and the timer that ends a slice.
 */

#include "kernel.h"
#include "apps.h"
#include "clock.h"
#include "power.h"
#include "uid.h"
#include "sched.h"
#include "bsod.h"
#include "novus/block.h"
#include "gdt.h"
#include "idt.h"
#include "irq.h"
#include "irqctx.h"
#include "klog.h"
#if CONFIG_NOVUS_KLOG_SELFTEST
#include "power.h"
#endif
#include "klog_store.h"
#include "lapic.h"
#include "msr.h"
#include "mm.h"
#include "pmm.h"
#include "vm.h"
#include "ipc.h"
#include "nd.h"
#include "panic.h"
#include "nwm.h"
#include "signal.h"
#include "sysinfo.h"
#include "net.h"
#include "serial.h"
#include "novu_service.h"
#include "nuc.h"
#include "win32.h"
#include "workqueue.h"
#include "../fs/vfs.h"
/* Local test aid: the boot USB log (usblog.c). */
#include "usblog.h"
#include "mountcfg.h"
#include "temp_clean.h"
#include "novus/usb.h"
#if CONFIG_NOVUS_DWM
#include "vidmem.h"
#include "crtc.h"
#endif

/* Written by trap.S: the stack the syscall gate switches to, and the
 * gate itself. */
extern UINT64 sys_kernel_rsp;
UINT8 *sched_user_fx; /* FXSAVE area for the ring-3 frame in trap.S */
extern void syscall_entry(void);

/* Enter a frame and iretq into it (trap.S). Never returns to the caller. */
extern void sched_enter(UINT64 frame) __attribute__((noreturn));

#define LAPIC_TIMER_DIV   0x3E0u
#define LAPIC_LVT_TIMER   0x320u
#define LAPIC_TIMER_INIT  0x380u
#define LAPIC_EOI         0xB0u

#define LAPIC_TIMER_FALLBACK_COUNT 200000u

static task_t g_tasks[SCHED_MAX_TASKS];

/* Descriptors belong to the program, not to the thread that happened to call
 * open(). sched_create_thread() used to memcpy the parent's table into the new
 * thread, which made each thread a private descriptor namespace: a file opened
 * in a worker thread was invisible to the main thread, and close() in one
 * thread left the other threads holding descriptors that were gone from the
 * medium's point of view while still looking open in their copy. Threads now
 * share one table through fd_owner. */
task_t *task_fd_table(task_t *t) {
  UINT32 guard = 0;

  if (t == NULL) {
    return NULL;
  }
  while (t->fd_owner != NULL && guard++ < SCHED_MAX_TASKS) {
    t = t->fd_owner;
  }
  return t;
}

/* Hand the descriptor table of `t` to a live thread before `t`'s slot is
 * reused. Without this, reaping the owner would leave its threads pointing at
 * a slot that is about to hold an unrelated program - whose descriptors the
 * threads would then read and close. The copy is only made when there is an
 * heir; a task with no threads left keeps its table and the caller clears it. */
void sched_fd_handoff(task_t *t) {
  task_t *heir = NULL;
  UINT32  i;

  if (t == NULL || t->fd_owner != NULL) {
    return;
  }
  for (i = 0; i < SCHED_MAX_TASKS; i++) {
    task_t *other = &g_tasks[i];

    if (other == t || other->state == TASK_FREE || other->state == TASK_EXITED) {
      continue;
    }
    if (other->fd_owner == t) {
      heir = other;
      break;
    }
  }
  if (heir == NULL) {
    return;
  }
  memcpy(heir->fd, t->fd, sizeof(heir->fd));
  memcpy(heir->fd_state, t->fd_state, sizeof(heir->fd_state));
  heir->fd_owner = NULL;
  for (i = 0; i < SCHED_MAX_TASKS; i++) {
    if (&g_tasks[i] != t && &g_tasks[i] != heir &&
        g_tasks[i].fd_owner == t) {
      g_tasks[i].fd_owner = heir;
    }
  }
}

int sched_fs_busy(const struct vfs_fs *fs, UINT32 ino) {
  for (UINT32 i = 0; i < SCHED_MAX_TASKS; i++) {
    const task_t *task = &g_tasks[i];
    if (task->state == TASK_FREE || task->state == TASK_EXITED) continue;
    if (task->fd_owner != NULL) continue; /* a thread borrows its owner's */
    for (UINT32 j = 0; j < TASK_FD_MAX; j++) {
      if (task->fd[j].used && task->fd[j].fs == fs &&
          (ino == 0u || task->fd[j].ino == ino)) return 1;
    }
  }
  return 0;
}

static task_t *g_current;
static task_t *g_first; /* head of the round-robin ring, set before the
                         * first switch so several tasks can be created
                         * while g_current is still NULL */
static int     g_need_resched;
/* Why the last reschedule was requested, as a bitmask. Temporary diagnostic:
 * a switch every tick is either the slice running out, a wake, or a park of
 * somebody else, and guessing which one has already cost several rounds. */
static UINT32  g_resched_why;
#define WHY_SLICE   (1u << 0)
#define WHY_WAITCHILD (1u << 1)
#define WHY_EXPIRE  (1u << 2)
#define WHY_KIDLE   (1u << 3)
#define WHY_EXIT    (1u << 4)
#define WHY_YIELD   (1u << 5)
#define WHY_PARK    (1u << 6)
#define WHY_WAKE    (1u << 7)
#define WHY_KILL    (1u << 8)
#define WHY_SUSPEND (1u << 9)
#define WHY_RESUME  (1u << 10)
#define SCHED_WHY(b) do { g_need_resched = 1; g_resched_why |= (b); } while (0)
static UINT32  g_next_id;
static UINT32  g_exit_count;
static UINT64  g_ticks;
static UINT64  g_busy_ticks;
#define SCHED_MONITOR_CPUS 4u
static UINT64  g_core_busy[SCHED_MONITOR_CPUS];
static UINT32  g_logged_switches;
/* Low-level tuning globals: base slice and scheduler mode (kernel/tune.h). */
static UINT32  g_sched_base_slice = SCHED_SLICE_TICKS;
static UINT32  g_sched_mode = TUNE_MODE_BALANCED;

/* Acceptance counters (2.3). They exist because the claims have to be
 * checkable: "no zombies pile up" and "no orphan leaks" are statements
 * about numbers, and a number nobody counts is a number nobody can check.
 *
 *   g_zombies_reaped     children whose status nobody ever collected
 *   g_orphans_reparented children moved to the init task
 *   g_reap_failures      reaps that could not complete
 *   g_lost_ticks         timer ticks the CPU never delivered
 */
static UINT32  g_zombies_reaped;
static UINT32  g_orphans_reparented;
static UINT32  g_reap_failures;
static UINT64  g_lost_ticks;
static UINT64  g_last_tick_ns;
static int     g_have_tick;
static int     g_tick_queued;
static UINT64  g_last_work_tick;
static int     g_clock_started;

/* The tick the clock was last read at, used to notice the ticks the CPU
 * coalesced while an interrupt was off. */
#define SCHED_TICK_NS CLOCK_TICK_NS

static void sched_deliver_signal(task_t *t, trap_frame_t *f);
static void sched_reap_zombies(void);
/* Set once sched_start() has entered ring 3. The per-tick subsystem hooks
 * (WM, sysinfo, network, update daemon, NovusDisplay) only make sense once
 * a real task is running; before that they touch uninitialised state. */
static int     g_sched_started;
static UINT32  g_preempt_depth;

/* A task that exited on the last switch. Its pages cannot be returned at
 * the point of the switch - the CPU is still running on its ring-0 stack
 * and CR3 still named it a few instructions earlier - so it waits here for
 * the next trap, which by then runs on another task's stack. */
static task_t *g_reap;

/* Kernel idle context (M8). When no task is READY the kernel must not
 * stop: the timer is what drives the desktop, and the taskbar has to stay
 * able to start a process again. This little stack and the loop below are
 * all that runs in that state - ring 0, no address space of its own. */
static UINT8 g_kidle_stack[8192] __attribute__((aligned(16)));
/* How many idle entries have explained themselves. The dump below used to
 * repeat on every entry, and a desktop that idles between every tick turned
 * the console into thousands of identical "[SCHED] task" lines - which also
 * buried any real message the sink still had budget for. The first few
 * entries carry the information; the rest are silence. */
static int   g_kidle_reported;
#define SCHED_KIDLE_REPORTS 4

/* Rotating start index for the round-robin scan. Kept separate from the
 * task ring so a link mistake can never hide a runnable task. */
static UINT32 g_pick_hint;

/* A READY task older than this outranks any wake (see task_pick_next).
 *
 * The bound has to be longer than one full rotation, not shorter. A desktop
 * with five runnable tasks and four-tick slices (the foreground window gets
 * sixteen) turns over every twenty to thirty ticks, so *every* wait is
 * eight ticks or more at each switch: a bound of eight meant pass zero always
 * found a winner and the woken pass below never ran. A client woken by a
 * keystroke then waited a whole rotation - six of those is the second-long
 * repaint - even though it was the only task with anything urgent to do.
 * Thirty-two ticks is still under half a second, so nothing can be starved for
 * long, but it leaves the wake path in charge during the ordinary rotation. */
#define SCHED_STARVE_TICKS 32u

/* ---- helpers ----------------------------------------------------------- */

static UINT32 task_slice(const task_t *t) {
  /* Foreground status scales only the tick budget; selection still scans
   * task slots from the rotating hint. Dispatch refreshes this budget when
   * the selected task is marked running. The doubling is what
   * sched_foreground_selftest checks (80:40 ticks), so it stays two: a
   * wider ratio was tried for the keystroke repaint and changed neither the
   * ladder nor the visible latency, so it is not worth the selftest churn.
   *
   * Tuning adds two layers on top: an explicit per-task slice override
   * (1..TUNE_SLICE_MAX) wins outright, otherwise the task's class and the
   * global mode scale the base budget. NORMAL/balanced is the historical
   * 4-tick slice, so unmodified boots keep the exact old timing. */
  UINT32 slice;
  UINT32 weight;

  if (t->slice_req != 0u) {
    slice = t->slice_req;
    if (slice > TUNE_SLICE_MAX) {
      slice = TUNE_SLICE_MAX;
    }
    return slice;
  }
  switch (t->sched_prio) {
  case TUNE_PRIO_IDLE: weight = 1u; break;  /* quarter share */
  case TUNE_PRIO_LOW:  weight = 2u; break;  /* half share */
  case TUNE_PRIO_HIGH: weight = 8u; break;  /* double share */
  default:             weight = 4u; break;  /* NORMAL */
  }
  slice = (g_sched_base_slice * weight + 3u) / 4u;
  if (slice == 0u) {
    slice = 1u;
  }
  if (t->foreground) {
    slice *= 2u;
  }
  if (slice > 64u) {
    slice = 64u;
  }
  return slice;
}

static int task_named(const task_t *t, const char *name) {
  const char *a = t->name;
  const char *b = name;

  while (*a != '\0' && *a == *b) {
    a++;
    b++;
  }
  return *a == '\0' && *b == '\0';
}

static void task_charge_tick(task_t *t) {
  t->ticks++;
  /* The idle task exists only to keep ring 3 busy while no user work is
   * runnable; it must not make the monitor report a busy CPU. Kernel idle
   * (g_current == NULL) never reaches here at all. Only the BSP runs the
   * scheduler today, so all active work is charged to core 0; the other
   * slots stay zero until an AP schedules tasks. */
  if (!task_named(t, "idle")) {
    g_busy_ticks++;
    g_core_busy[0]++;
  }
  if (t->slice > 0u) {
    t->slice--;
  }
  if (t->slice == 0u) {
    SCHED_WHY(WHY_SLICE);
  }
}

/* Kernel stacks live in a static pool, one slot per task slot.
 *
 * Asking the PMM for 16 contiguous pages at run time works exactly once:
 * the bitmap's first-fit hands out the same run every attempt, so as soon
 * as a spawn/exit cycle leaves a hole at the bottom of the heap the search
 * can never succeed again - start-up was fine, the first relaunch was not.
 * A fixed pool has no such failure mode and costs 64 KiB of BSS per slot. */
static UINT8 g_kstacks[SCHED_MAX_TASKS][SCHED_KSTACK_PAGES * 4096u]
    __attribute__((aligned(16)));

static void *kstack_for(task_t *t) {
  UINT32 slot = (UINT32)(t - &g_tasks[0]);

  if (slot >= SCHED_MAX_TASKS) {
    return NULL;
  }
  return g_kstacks[slot];
}

static void task_build_frame(task_t *t, UINT64 entry, UINT64 user_rsp) {
  trap_frame_t *f =
      (trap_frame_t *)(UINTN)(t->kstack_top - sizeof(trap_frame_t));

  memset(f, 0, sizeof(*f));
  f->rip = entry;
  /* The frame stays 64-bit (iretq), but a compatibility task gets CS.L=0.
   * Its ESP is the low half of RSP; loaders must hand us a <4 GiB stack. */
  f->cs = (t->abi == TASK_ABI_WOW32) ? GDT_SEL_UCODE32 : GDT_SEL_UCODE;
  f->rflags = 0x202u; /* IF, so the task can be preempted */
  f->rsp = user_rsp;
  f->ss = GDT_SEL_UDATA;
  t->rsp = (UINT64)(UINTN)f;
}

/* Take a dead task out of the round-robin ring. A FREE slot must not be
 * reachable through `next`, or reusing it would splice it into the ring
 * twice and make task_pick_next() walk in circles. */
static void task_unlink(task_t *t) {
  task_t *p;
  UINT32  guard = 0;

  if (g_first == NULL) {
    t->next = NULL;
    return;
  }
  if (g_first == t && t->next == t) {
    g_first = NULL;
    t->next = NULL;
    return;
  }
  p = g_first;
  while (p->next != t && p->next != NULL && ++guard < SCHED_MAX_TASKS) {
    p = p->next;
  }
  if (p->next == t) {
    p->next = t->next;
  }
  if (g_first == t) {
    g_first = t->next;
  }
  t->next = NULL;
}

/* Find a live task of the same thread group that is still running. It is
 * the one that takes over the shared address space when the group leader
 * goes away: a leader that exits while its threads still run must not take
 * their pages with it. */
static task_t *task_group_survivor(const task_t *t) {
  UINT32 i;

  for (i = 0; i < SCHED_MAX_TASKS; i++) {
    task_t *other = &g_tasks[i];

    if (other == t || other->state == TASK_FREE || other->state == TASK_EXITED) {
      continue;
    }
    if (other->tgid == t->tgid) {
      return other;
    }
  }
  return NULL;
}

/* Return everything an exited task owned: its user pages and page tables
 * through vm_space_free, and its ring-0 stack. Only safe from another
 * task's stack and with another CR3 installed, which is what the caller
 * guarantees. */
static void task_reap(task_t *t) {
  UINT32 freed;
  UINT64 pml4;

  /* EXITED only. A slot can be reused between the moment a task is queued
   * for reaping and the reap itself, and freeing the *new* owner's space
   * from a stale pointer would take a running app down with it. */
  if (t == NULL || t == g_current || t->state != TASK_EXITED) {
    return;
  }
  /* vm_space_free() clears the space, so remember what it was for the log
   * - it is the one number that says "this task's tables are gone". */
  pml4 = t->space.pml4_phys;

  /* A thread group shares one address space, so the space is freed when
   * the last task of the group goes away and not before. */
  if (t->owns_space) {
    task_t *survivor = task_group_survivor(t);

    if (survivor != NULL) {
      survivor->owns_space = 1;
      t->owns_space = 0;
    }
  }

  if (t->owns_space && pml4 != 0u) {
    freed = vm_space_free(&t->space);
    /* The kernel stack belongs to the static pool, not to the PMM: nothing
     * to release, and the next task in this slot reuses it. */
    kputs("[REAP] ");
    kputs(t->name);
    kputs(": ");
    kputs_hex((UINT64)freed);
    kputs(" pages back, pml4=");
    kputs_hex(pml4);
    kputs(", free=");
    kputs_hex(pmm_free_count());
    kputs("\n");
  }
  /* The identity and its budgets belong to the program, not to the slot:
   * give them back before another program can reuse this task entry. A
   * thread borrows the leader's identity, so only the owner gives it
   * back - otherwise the first thread to end would take the program's
   * capabilities with it. */
  if (t->owns_uid && t->uid != 0u) {
    uid_release((uid_t)t->uid);
  }
  t->uid = 0;
  t->owns_uid = 0;
  task_unlink(t);
  t->cr3 = 0;
  t->kstack_top = 0;
  t->kstack_phys = 0;
  t->rsp = 0;
  /* A forked child's slot is kept until its parent collects the status;
   * freeing it here would make wait() answer for a task that no longer
   * exists. */
  if (t->waitable) {
    return;
  }
  t->exit_code = 0;
  /* Last: the slot is only reusable once nothing above can still need it.
   * Descriptors go with it - a task that skipped exit_resources() (killed
   * before it ever ran, say) must not leave a thread pointing at a slot that
   * is about to hold another program. */
  sched_fd_handoff(t);
  memset(t->fd, 0, sizeof(t->fd));
  memset(t->fd_state, 0, sizeof(t->fd_state));
  t->fd_owner = NULL;
  t->state = TASK_FREE;
}

static task_t *task_find_free(void) {
  UINT32 i;

  for (i = 0; i < SCHED_MAX_TASKS; i++) {
    if (g_tasks[i].state == TASK_FREE) {
      return &g_tasks[i];
    }
  }
  return NULL;
}

/* Longest READY-to-running delay seen since the counters were last taken, in
 * ticks. Printed by the WM with its keystroke ladder: it is what separates
 * "the client was slow" from "the scheduler made the client wait". The name
 * of the task that waited is kept too - a delay is only actionable once it is
 * attributed. */
static UINT32       g_wlat_max;
static const char  *g_wlat_name = "?";
/* Bounded diagnostics for a wake that found its owner parked elsewhere. */
static UINT32       g_wake_miss;
/* One task can be watched at a time (the client the WM just handed a key
 * to). Every transition of that task is printed with the tick, so "the
 * character appears a second later" stops being a guess: park -> wake ->
 * dispatch shows the scheduler's share, and the gap from dispatch to the
 * client's first IPC send (logged by ipc.c) is the client's own share. */
static UINT64       g_watch_pid;
/* Dispatches since the watch was armed: tells a stalled scheduler (small)
 * from a scheduler that keeps picking somebody else (large). */
static UINT32       g_switch_count;
static UINT32       g_watch_sw0;
static UINT32       g_watch_lines;
/* Ticks the watched task actually held the CPU, and how many times it was
 * dispatched, both since the watch was armed. The two together say whether a
 * slow key is the scheduler's fault (few ticks of CPU spread over many
 * dispatches) or the client's (it burns a whole slice and still is not done).
 * Printing the ladder alone could not tell those apart. */
static UINT32       g_watch_cpu;
static UINT32       g_watch_runs;

void sched_watch(UINT64 pid) {
  UINT32 i;

  g_watch_pid = pid;
  g_watch_lines = 0;
  g_watch_sw0 = g_switch_count;
  g_watch_cpu = 0;
  g_watch_runs = 0;
  for (i = 0; i < SCHED_MAX_TASKS; i++) {
    const task_t *t = &g_tasks[i];

    if (t->pid == pid && t->state != TASK_FREE) {
      /* The state at the moment the key was handed over decides which
       * explanation fits: BLOCKED on its inbox (a wake has to hit), READY
       * (the wake has nothing to do and the wait is a rotation), or
       * BLOCKED on a plain timeout (a message cannot reach it at all). */
      kputs("[SW] arm pid=");
      kputs_hex(pid);
      kputs(" st=");
      kputs_hex(t->state);
      kputs(" wp=");
      kputs_hex(t->wait_port);
      kputs(" rt=");
      kputs_hex(t->ready_tick);
      kputs(" t=");
      kputs_hex(g_ticks);
      kputs("\n");
      return;
    }
  }
}

static void sched_watch_note(const char *what, UINT64 extra) {
  int summary = (what[0] == 'p' && what[1] == 'a');

  /* The closing summary line is the measurement, so it is never dropped; the
   * ladder above it stays bounded. Forty was too small: one keystroke walk
   * prints a pre/ready-seen pair per tick and used the budget up before the
   * park line that carries runs/cpu ever got printed. */
  if (g_watch_pid == 0u || (!summary && g_watch_lines >= 240u)) {
    return;
  }
  g_watch_lines++;
  kputs("[SW] ");
  kputs(what);
  kputs(" t=");
  kputs_hex(g_ticks);
  kputs(" x=");
  kputs_hex(extra);
  /* The closing line of a walk: how many dispatches the client needed and how
   * much CPU it actually got. A frame that ends after "runs=5 cpu=5" is the
   * scheduler handing out one tick per rotation; "runs=5 cpu=40" is the client
   * spending a full quantum five times and is a render problem, not a
   * scheduling one. */
  if (summary) {
    kputs(" runs=");
    kputs_hex(g_watch_runs);
    kputs(" cpu=");
    kputs_hex(g_watch_cpu);
  }
  kputs("\n");
}

UINT32 sched_wake_latency_take(void) {
  UINT32 v = g_wlat_max;

  g_wlat_max = 0;
  return v;
}

/* Woken first, then longest-waiting.
 *
 * The scan used to stop at the first READY slot after the rotating hint, and
 * a woken task therefore waited for the rotation to come round again: with
 * seven tasks and four-tick slices that is up to twenty-eight ticks per wake,
 * which is why a typed character took a second to appear even though input
 * decoding and the WM were sub-millisecond. Ordering strictly by ready_tick is
 * not enough either - a task that sleeps one tick every iteration is ready
 * again immediately, so the freshly woken client still lands behind it.
 *
 * Two passes: a task that became READY because something woke it runs next
 * (it was waiting for exactly the event that just arrived); after that the
 * longest-waiting READY task, so the rotation still gives every task its turn
 * and nothing can pin the CPU by never sleeping. */
static task_t *task_pick_next(void) {
  task_t *best = NULL;
  UINT32  i;

  /* Pass zero: starvation guard.
   *
   * The woken pass below hands the CPU to whoever an event just unblocked,
   * and on a desktop four clients wake on *every* tick (each polls its inbox
   * on a timer). A task that is READY but not woken - the client preempted
   * halfway through drawing a keystroke - is therefore never selected by that
   * pass, and the longest-waiting pass behind it is never reached while any
   * wake is pending. Measured: the terminal sat READY with the oldest
   * ready_tick in the table for 96 ticks while every other task was picked in
   * turn, which is exactly the "the character shows up a second later"
   * report. A task that has waited longer than a couple of slices outranks a
   * wake; the bound keeps woken tasks ahead in the normal case. */
  for (i = 0; i < SCHED_MAX_TASKS; i++) {
    task_t *t = &g_tasks[i];

    if (t->state != TASK_READY) {
      continue;
    }
    /* A single worker pass ends in a one-tick sleep. Run it promptly
     * even with a full run queue; parking returns to normal arbitration. */
    if (t->tick_worker && (t->woken || g_tick_queued)) {
      t->woken = 0;
      return t;
    }
    if ((UINT32)(g_ticks - t->ready_tick) < SCHED_STARVE_TICKS) {
      continue;
    }
    if (best == NULL || (INT32)(t->ready_tick - best->ready_tick) < 0) {
      best = t;
    }
  }
  if (best != NULL) {
    best->woken = 0;
    g_pick_hint = ((UINT32)(best - &g_tasks[0]) + 1u) % SCHED_MAX_TASKS;
    return best;
  }
  best = NULL;

  for (i = 0; i < SCHED_MAX_TASKS; i++) {
    UINT32  idx = (g_pick_hint + i) % SCHED_MAX_TASKS;
    task_t *t = &g_tasks[idx];

    if (t->state == TASK_READY && t->woken != 0u) {
      if (best == NULL || t->sched_prio > best->sched_prio) {
        best = t;
      }
    }
  }
  if (best != NULL) {
    UINT32 idx = (UINT32)(best - &g_tasks[0]);

    best->woken = 0;
    g_pick_hint = (idx + 1u) % SCHED_MAX_TASKS;
    return best;
  }
  for (i = 0; i < SCHED_MAX_TASKS; i++) {
    UINT32  idx = (g_pick_hint + i) % SCHED_MAX_TASKS;
    task_t *t = &g_tasks[idx];

    if (t->state != TASK_READY) {
      continue;
    }
    /* Signed difference, so the comparison survives a tick wrap. A higher
     * tuning class wins first; equal classes keep the oldest-waiting order
     * exactly as before (all NORMAL preserves the historical rotation). */
    if (best == NULL || t->sched_prio > best->sched_prio ||
        (t->sched_prio == best->sched_prio &&
         (INT32)(t->ready_tick - best->ready_tick) < 0)) {
      best = t;
    }
  }
  if (best != NULL) {
    g_pick_hint = ((UINT32)(best - &g_tasks[0]) + 1u) % SCHED_MAX_TASKS;
  }
  return best;
}

static int task_name_alive(const char *name) {
  UINT32 i;
  UINT32 k;

  for (i = 0; i < SCHED_MAX_TASKS; i++) {
    const task_t *t = &g_tasks[i];

    if (t->state == TASK_FREE || t->state == TASK_EXITED) {
      continue;
    }
    for (k = 0; k < sizeof(t->name) && t->name[k] == name[k]; k++) {
      if (name[k] == '\0') {
        return 1;
      }
    }
  }
  return 0;
}

/* One line per idle task left in the table, so "the machine looks frozen"
 * comes with the reason attached. */
static void sched_dump_tasks(void) {
  UINT32 i;

  for (i = 0; i < SCHED_MAX_TASKS; i++) {
    const task_t *t = &g_tasks[i];

    if (t->state == TASK_FREE) {
      continue;
    }
    kputs("[SCHED]   task ");
    kputs(t->name);
    kputs(" pid=");
    kputs_hex(t->pid);
    kputs(" state=");
    kputs_hex(t->state);
    kputs("\n");
  }
}

/* Kernel idle. Nothing is runnable, so this is the only place the machine
 * can look at its disks without racing a transfer: a device that has seen
 * no I/O for the configured timeout gets spun down here (blkdev.h). The
 * timer still wakes the loop every tick, so the table is examined once a
 * second rather than on every wake-up - a spin-down is a command round
 * trip, not a comparison. */
static void sched_kernel_idle(void) {
  UINT64 last_sweep = 0;

  for (;;) {
    __asm__ volatile("sti; hlt");
    /* Leave the queue to SYS_WORKRUN. This small, disposable idle stack
     * cannot host the compositor or a disk-backed application launch. */
    /* Hot-plug and log-medium retries can block on a device: this is the
     * only context where that time is not taken from the input tick. The
     * function enforces its own millisecond cadence, so waking on every
     * tick does not mean scanning on every tick. */
    usb_housekeeping();
    mountcfg_poll();
    if (sched_ticks() - last_sweep >= 100u) {
      last_sweep = sched_ticks();
      blkdev_idle_sweep(0);
      /* Local test aid: nothing is runnable, so this is the safe moment to
       * push the rest of the kernel log onto the boot USB stick. */
      usblog_flush(0);
    }
  }
}

/* A ring-0 frame that iretq's into sched_kernel_idle(). Built fresh each
 * time: the loop never returns, so its stack is only ever used by the
 * interrupt that will bring a task back. */
static UINT64 sched_kidle_frame(void) {
  UINT64        top = (UINT64)(UINTN)g_kidle_stack + sizeof(g_kidle_stack);
  trap_frame_t *f = (trap_frame_t *)(UINTN)(top - sizeof(trap_frame_t));

  memset(f, 0, sizeof(*f));
  f->rip = (UINT64)(UINTN)sched_kernel_idle;
  f->cs = GDT_SEL_KCODE;
  f->rflags = 0x202u; /* IF: the timer has to keep firing */
  f->rsp = (UINT64)(UINTN)g_kidle_stack + 16u;
  f->ss = GDT_SEL_KDATA;
  tss_set_rsp0(top);
  sys_kernel_rsp = top;
  return (UINT64)(UINTN)f;
}

/* Enter the kernel idle context: drop the dead task, give the kernel its
 * own page tables back, and return the frame to iretq into. */
static UINT64 sched_enter_kidle(void) {
  if (g_kidle_reported < SCHED_KIDLE_REPORTS) {
    g_kidle_reported++;
    kputs("[SCHED] no runnable task: kernel idle, desktop keeps running\n");
    sched_dump_tasks();
  }
  if (g_current != NULL && g_current->state == TASK_EXITED) {
    g_reap = g_current;
  }
  g_current = NULL;
  sched_user_fx = NULL;
  vm_switch_cr3(mm_kernel_cr3());
  /* The kernel idle context is ring 0 and has no TEB; leaving a user's
   * %fs base installed here would let kernel code dereference a pointer
   * into that task's address space after it has been switched out. */
  msr_write(MSR_FS_BASE, 0u);
  return sched_kidle_frame();
}

/* ---- public ------------------------------------------------------------ */

void sched_init(UINT64 mmap, UINT64 size, UINT64 stride) {
  UINT64 base;
  UINT32 timer_count;

  memset(g_tasks, 0, sizeof(g_tasks));
  g_current = NULL;
  sched_user_fx = NULL;
  g_first = NULL;
  g_need_resched = 0;
  /* pid 0 is the kernel's own identity and the "no port" sentinel. The
   * first ring-3 task (idle) must not take it: a task with pid 0 made
   * sched_wake_port(0) wake every sleeper and made its inbox unreachable. */
  g_next_id = 1;
  g_exit_count = 0;
  g_ticks = 0;
  g_busy_ticks = 0;
  for (UINT32 ci = 0; ci < SCHED_MONITOR_CPUS; ci++) {
    g_core_busy[ci] = 0;
  }
  g_lost_ticks = 0;
  g_have_tick = 0;
  g_tick_queued = 0;
  g_last_work_tick = 0;
  g_clock_started = 0;
  g_sched_started = 0;
  g_reap = NULL;
  g_sched_base_slice = SCHED_SLICE_TICKS;
  g_sched_mode = TUNE_MODE_BALANCED;
  (void)sched_selftest();

  gdt_init();
  idt_init();

  /* syscall was #UD until here: EFER.SCE is what turns it on, LSTAR is
   * where it lands, STAR supplies the ring-0 selectors, FMASK clears IF
   * on the way in (the entry runs before the stack is trusted). */
  /* NX: CPUID.80000001H:EDX[20]. QEMU and every x86_64 CPU made since
   * 2004 set it; without it the NX bit in the page tables is ignored and
   * user data would be executable again. */
  {
    UINT32 eax = 0x80000001u, ebx, ecx, edx;

    __asm__ volatile("cpuid"
                     : "+a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx));
    if ((edx & (1u << 20)) != 0u) {
      msr_write(MSR_EFER, msr_read(MSR_EFER) | (1ULL << 11));
      kputs("[SCHED] NX enabled: data pages are not executable\n");
    }
    (void)ebx;
    (void)ecx;
  }
  msr_write(MSR_EFER, msr_read(MSR_EFER) | EFER_SCE);
  msr_write(MSR_STAR,
            ((UINT64)GDT_SEL_KCODE << 32) | ((UINT64)GDT_SEL_UCODE << 48));
  msr_write(MSR_LSTAR, (UINT64)(UINTN)syscall_entry);
#if CONFIG_NOVUS_SMEP_SMAP
  msr_write(MSR_FMASK, 0x200u | 0x400u | (1u << 18)); /* IF, DF and AC */
#else
  msr_write(MSR_FMASK, 0x200u | 0x400u); /* IF and DF */
#endif
  kputs("[SCHED] syscall gate at ");
  kputs_hex((UINT64)(UINTN)syscall_entry);
  kputs("\n");

  base = lapic_base();
  if (base == 0) {
    kputs("[SCHED] WARN no LAPIC: no timer, no preemption\n");
    return;
  }
  timer_count = lapic_timer_calibrate(mmap, size, stride);
  if (timer_count == 0u) {
    timer_count = LAPIC_TIMER_FALLBACK_COUNT;
    kputs("[SCHED] WARN LAPIC calibration unavailable; fallback count ");
  } else {
    kputs("[SCHED] LAPIC calibrated count ");
  }
  lapic_write(base, LAPIC_TIMER_DIV, 0x3u); /* divide by 16 */
  lapic_write(base, LAPIC_LVT_TIMER,
              IDT_TIMER_VECTOR | (1u << 17)); /* periodic */
  lapic_write(base, LAPIC_TIMER_INIT, timer_count);
  kputs("[SCHED] timer armed: vector 32, initial count ");
  kputs_hex(timer_count);
  kputs("\n");
}

/* ---- launch parent ---------------------------------------------------- */

/* See sched.h: launches answered from the tick must record the request's
 * sender, not the task the timer happened to interrupt. */
static UINT64 g_launch_parent;

void sched_set_launch_parent(UINT64 pid) { g_launch_parent = pid; }

/* The parent for a task about to be built: the explicit requester while it is
 * still alive, else the running task (a real spawn syscall runs in its
 * caller's context, so g_current is the requester there). One-shot: the
 * value is taken whatever the outcome, so a launch that fails part-way cannot
 * leave the next unrelated task parented to a stale pid. */
static UINT64 sched_parent_pid(void) {
  UINT64 parent = g_launch_parent;
  UINT32 i;

  g_launch_parent = 0u;
  if (parent != 0u) {
    for (i = 0; i < SCHED_MAX_TASKS; i++) {
      if (g_tasks[i].state != TASK_FREE && g_tasks[i].pid == parent) {
        return parent;
      }
    }
    return 0u;
  }
  return g_current != NULL ? g_current->pid : 0u;
}

task_t *sched_create_user_ex(const char *name, const vm_space_t *space,
                             UINT64 entry, UINT64 user_rsp, UINT8 abi,
                             UINT32 uid) {
  task_t *t = task_find_free();
  UINT8  *kstack;
  UINT32  i;

  if (t == NULL) {
    kputs("[SCHED] no free task slot for ");
    kputs(name);
    kputs("\n");
    sched_dump_tasks();
    return NULL;
  }
  kstack = (UINT8 *)kstack_for(t);
  if (kstack == NULL) {
    kputs("[SCHED] ERROR: no kernel stack slot\n");
    return NULL;
  }

  memset(t, 0, sizeof(*t));
  t->id = (int)g_next_id++;
  t->pid = (UINT64)t->id;
  t->ppid = sched_parent_pid();
  /* A task that is not a thread is a group of one: it is its own thread
   * group leader, it owns its address space and it owns its identity. */
  t->tid = t->pid;
  t->tgid = t->pid;
  t->group_threads = 1;
  t->owns_space = 1;
  t->owns_uid = (uid != 0u) ? 1u : 0u;
  /* READY only once cr3, rsp and the frame are valid: a timer between this
   * point and task_build_frame() would otherwise switch to a task with
   * cr3 == 0 and rsp == 0. */
  t->state = TASK_FREE;
  t->abi = abi;
  /* The identity must be in place before the task is visible to the
   * scheduler: a tick between "READY" and "uid bound" would run an
   * application with the kernel's capabilities. */
  t->uid = uid;
  if (uid != 0u) {
    uid_bind_pid((uid_t)uid, t->pid);
  }
  signal_reset(&t->sig);
  t->cr3 = space->pml4_phys;
  t->space = *space;
  t->kstack_top = (UINT64)(UINTN)(kstack + SCHED_KSTACK_PAGES * 4096u);
  t->kstack_phys = virt_to_phys(kstack);
  t->sched_prio = TUNE_PRIO_NORMAL;
  t->slice = task_slice(t);
  t->started = (UINT32)g_ticks;
  t->exit_code = -1;
  /* Power-on x87 control word and MXCSR. The other fields were zeroed. */
  t->fx_state[0] = 0x7fu;
  t->fx_state[1] = 0x03u;
  t->fx_state[25] = 0x1fu;
  for (i = 0; i < sizeof(t->name) - 1u && name[i] != '\0'; i++) {
    t->name[i] = name[i];
  }
  /* Every task gets an inbox port named by its pid (M6): that is the
   * address a server replies to, and the reason hdr.sender is enough. */
  (void)ipc_task_attach(t->pid);
  task_build_frame(t, entry, user_rsp);
  t->state = TASK_READY;
  t->ready_tick = (UINT32)g_ticks;
  t->woken = 1; /* a new task runs before the rotation gets back to it */

  /* Ring the task into the round-robin list behind the current head. */
  if (g_first == NULL) {
    g_first = t;
    t->next = t;
  } else {
    t->next = g_first->next;
    g_first->next = t;
  }
  return t;
}

task_t *sched_create_user(const char *name, const vm_space_t *space,
                          UINT64 entry, UINT64 user_rsp) {
  return sched_create_user_ex(name, space, entry, user_rsp, TASK_ABI_NUC, 0u);
}

INT64 sched_fork(const trap_frame_t *frame) {
  task_t *parent = g_current;
  task_t *child;
  vm_space_t copy;
  uid_t cuid = UID_KERNEL;

  if (parent == NULL || parent->abi != TASK_ABI_NUC ||
      task_find_free() == NULL || vm_space_clone(&copy, &parent->space) != 0)
    return -1;
  /* The child is the same program: give it its own identity with the
   * parent's capabilities and budget. Inheriting uid 0 would have made
   * every forked process the kernel. */
  if (parent->uid != 0u) {
    const uid_res_t *pr = uid_get((uid_t)parent->uid);

    if (pr == 0) {
      vm_space_free(&copy);
      return -1;
    }
    cuid = uid_alloc(parent->name, pr->caps, pr->mem_pages_max);
    if (cuid == UID_KERNEL) {
      vm_space_free(&copy);
      return -1;
    }
  }
  child = sched_create_user_ex(parent->name, &copy, frame->rip, frame->rsp,
                               TASK_ABI_NUC, (UINT32)cuid);
  if (child == NULL) {
    vm_space_free(&copy);
    if (cuid != UID_KERNEL) {
      uid_release(cuid);
    }
    return -1;
  }
  child->waitable = 1;
  child->sandbox_flags = parent->sandbox_flags;
  /* A fork starts a group of one, like any other task. */
  child->tid = child->pid;
  child->tgid = child->pid;
  child->group_threads = 1;
  child->owns_space = 1;
  child->owns_uid = (cuid != UID_KERNEL) ? 1u : 0u;
  child->zombie_since = 0u;
  /* Scheduling tuning follows the program across fork, like nice value. */
  child->sched_prio = parent->sched_prio;
  child->slice_req = parent->slice_req;
  child->slice = task_slice(child);
  /* fork() copies the descriptors the *program* has, so read them through the
   * owner: the caller may be a thread, whose own fd[] is unused now that
   * threads share the group's table. */
  {
    task_t *ptab = task_fd_table(parent);

    memcpy(child->fd, ptab->fd, sizeof(child->fd));
    memcpy(child->fd_state, ptab->fd_state, sizeof(child->fd_state));
  }
  memcpy(child->fx_state, parent->fx_state, sizeof(child->fx_state));
  trap_frame_t *saved = (trap_frame_t *)(UINTN)child->rsp;
  *saved = *frame;
  saved->rax = 0;
  return (INT64)child->pid;
}

/* waitpid(pid, options, status_ptr).
 *
 * The old wait() could only be asked for one specific child and could
 * only block. waitpid is the general form: any child, non-blocking, and a
 * place to put the exit status. It is also what the init task uses to
 * collect the orphans that are reparented to it.
 *
 * Returns the pid of the collected child, 0 when WNOHANG found nothing
 * ready, or -ECHILD when the caller has no child at all. */
INT64 sched_waitpid(INT64 pid, UINT32 options, UINT64 status_ptr) {
  task_t *parent = g_current;
  task_t *match = NULL;
  UINT32  i;

  if (parent == NULL) {
    return -(INT64)SVC_EINVAL;
  }
  /* Two passes: first look for a child that has already exited, then
   * decide whether to block. Looking for an exited child first is what
   * makes waitpid(-1) return the first child that finished rather than
   * the first child that was created. */
  for (i = 0; i < SCHED_MAX_TASKS; i++) {
    task_t *child = &g_tasks[i];

    if (child->state == TASK_FREE || child->ppid != parent->pid ||
        !child->waitable) {
      continue;
    }
    if (pid > 0 && (INT64)child->pid != pid) {
      continue;
    }
    if (child->state == TASK_EXITED) {
      match = child;
      break;
    }
    if (match == NULL) {
      match = child; /* a live child: the caller has children */
    }
  }
  if (match == NULL) {
    return -(INT64)SVC_ECHILD;
  }
  if (match->state != TASK_EXITED) {
    if ((options & SCHED_WNOHANG) != 0u) {
      return 0;
    }
    /* Block. The parent is woken by report_exit() when a child ends. */
    parent->wait_child = (pid > 0) ? (UINT64)pid : 0u;
    parent->wait_any = (pid > 0) ? 0u : 1u;
    parent->wait_want_pid = 1;
    parent->wait_status_ptr = status_ptr;
    parent->state = TASK_BLOCKED;
    SCHED_WHY(WHY_WAITCHILD);
    return 0; /* the real answer is written into the frame on the wake-up */
  }
  {
    UINT64 child_pid = match->pid;
    UINT32 code = (UINT32)match->exit_code;

    match->waitable = 0;
    match->wait_any = 0;
    /* g_reap may still point here on the first trap after the child exit. */
    if (g_reap == match) {
      g_reap = NULL;
    }
    if (status_ptr != 0u) {
      INT64 status = (INT64)code;

      (void)user_copy(parent->cr3, status_ptr, &status, sizeof(status), 1);
    }
    task_reap(match);
    return (INT64)child_pid;
  }
}

/* Start a thread inside the caller's address space.
 *
 * The thread shares the caller's pages: that is what makes it a thread
 * and not a process. It gets its own task slot, its own kernel stack and
 * its own register state, and it runs like any other task - which is what
 * the scheduler already knows how to do.
 *
 * The stack belongs to the caller's address space, so the caller maps it
 * (or asks the kernel to map one). The kernel never frees it: the thread
 * group owns it. */
INT64 sched_clone_thread(const trap_frame_t *frame, UINT64 entry, UINT64 arg,
                         UINT64 stack) {
  task_t *parent = g_current;
  task_t *child;
  UINT8  *kstack;
  trap_frame_t *saved;
  UINT32  i;

  if (parent == NULL || parent->abi != TASK_ABI_NUC || frame == NULL) {
    return -(INT64)SVC_EINVAL;
  }
  /* A thread needs an entry point in user space. A kernel address would
   * let a program run kernel code with the kernel's rights. */
  if (entry == 0u || entry >= 0x0000800000000000ULL) {
    return -(INT64)SVC_EFAULT;
  }
  child = task_find_free();
  if (child == NULL) {
    /* The table is full: refuse with an error rather than a crash. */
    return -(INT64)SVC_EAGAIN;
  }
  kstack = (UINT8 *)kstack_for(child);
  if (kstack == NULL) {
    return -(INT64)SVC_ENOMEM;
  }
  memset(child, 0, sizeof(*child));
  child->id = (int)g_next_id++;
  child->pid = (UINT64)child->id;
  child->tid = child->pid;
  child->tgid = parent->tgid != 0u ? parent->tgid : parent->pid;
  child->ppid = parent->pid;
  child->is_thread = 1;
  /* The group leader keeps the address space; the thread borrows it. */
  child->owns_space = 0;
  /* ... and the identity. The thread runs with the group's capabilities
   * and spends the group's budget. */
  child->owns_uid = 0;
  child->uid = parent->uid;
  child->sandbox_flags = parent->sandbox_flags;
  child->abi = parent->abi;
  child->state = TASK_FREE;
  child->exit_code = -1;
  child->foreground = parent->foreground;
  child->sched_prio = parent->sched_prio;
  child->slice_req = parent->slice_req;
  child->slice = task_slice(child);
  child->started = (UINT32)g_ticks;
  child->fx_state[0] = 0x7fu;
  child->fx_state[1] = 0x03u;
  child->fx_state[25] = 0x1fu;
  for (i = 0; i < sizeof(child->name) - 1u && parent->name[i] != '\0'; i++) {
    child->name[i] = parent->name[i];
  }
  /* The shared pages: the same page table, the same mappings. */
  child->space = parent->space;
  child->cr3 = parent->cr3;
  signal_reset(&child->sig);
  /* The descriptors are the program's, not the thread's: point at the table
   * the parent uses (the parent may itself be a thread). Nothing is copied,
   * so open()/close()/dup() in any thread is visible to all of them - and a
   * forked child still gets its own copy, see sched_create_user(). */
  child->fd_owner = (parent->fd_owner != NULL) ? parent->fd_owner : parent;
  memcpy(child->fx_state, parent->fx_state, sizeof(child->fx_state));

  child->kstack_top = (UINT64)(UINTN)(kstack + SCHED_KSTACK_PAGES * 4096u);
  child->kstack_phys = virt_to_phys(kstack);
  (void)ipc_task_attach(child->pid);

  /* The thread's first frame: the entry point in RIP, the argument in
   * RDI, the stack the caller provided. */
  saved = (trap_frame_t *)(UINTN)(child->kstack_top - sizeof(trap_frame_t));
  memset(saved, 0, sizeof(*saved));
  saved->rip = entry;
  saved->cs = GDT_SEL_UCODE;
  saved->rflags = 0x202u;
  saved->rsp = stack;
  saved->ss = GDT_SEL_UDATA;
  saved->rdi = arg;
  saved->rax = 0;
  child->rsp = (UINT64)(UINTN)saved;

  child->state = TASK_READY;
  child->ready_tick = (UINT32)g_ticks;
  child->woken = 1;

  if (g_first == NULL) {
    g_first = child;
    child->next = child;
  } else {
    child->next = g_first->next;
    g_first->next = child;
  }
  return (INT64)child->pid;
}

INT64 sched_wait(UINT64 pid) {
  if (g_current == NULL || pid == 0u || pid == g_current->pid) return -1;
  for (UINT32 i = 0; i < SCHED_MAX_TASKS; i++) {
    task_t *child = &g_tasks[i];

    if (child->state == TASK_FREE || child->pid != pid ||
        child->ppid != g_current->pid || !child->waitable) continue;
    if (child->state == TASK_EXITED) {
      UINT32 code = (UINT32)child->exit_code;

      child->waitable = 0;
      /* g_reap may still point here on the first trap after child exit. */
      if (g_reap == child) g_reap = NULL;
      task_reap(child);
      return code;
    }
    g_current->wait_child = pid;
    g_current->wait_any = 0;
    g_current->wait_want_pid = 0;
    g_current->wait_status_ptr = 0;
    g_current->state = TASK_BLOCKED;
    SCHED_WHY(WHY_WAITCHILD);
    return 0; /* Child exit writes the real result into the saved frame. */
  }
  return -1;
}

void sched_preempt_disable(void) {
  UINT64 flags = irq_save();
  g_preempt_depth++;
  irq_restore(flags);
}

void sched_preempt_enable(void) {
  UINT64 flags = irq_save();
  g_preempt_depth--;
  irq_restore(flags);
}

void sched_log_checkpoint(int force) {
  UINT64 flags;

  if (irqctx_active()) return;
  flags = irq_save();
  sched_preempt_disable();
  irq_restore(0x200u);
  klog_store_service(force);
  (void)irq_save();
  sched_preempt_enable();
  irq_restore(flags);
}

UINT64 sched_switch_frame(UINT64 current_frame) {
  task_t *next;

  if (g_preempt_depth != 0u) return current_frame;

  /* Reap the task that exited on the previous switch. This runs on the
   * stack of whatever task is running now, with its CR3 installed, so the
   * dead task's stack and tables are genuinely idle. */
  if (g_reap != NULL) {
    task_t *dead = g_reap;

    g_reap = NULL;
    task_reap(dead);
  }

  /* Before sched_start() nothing may be switched in: the frame being
   * returned belongs to kernel code on the BSP (the boot menu or the
   * desktop bring-up), there is no task frame to save, and entering the
   * idle task from here loses the kernel thread for good. Return the frame
   * untouched and let the caller iretq straight back. */
  if (!g_sched_started) {
    return current_frame;
  }

  if (g_current != NULL) {
    if (g_current->state == TASK_RUNNING) {
      /* Save the frame and put the task back in the ring: without the
       * state change it would be RUNNING forever and never picked again,
       * which is how a scheduled-out idle task disappears. */
      g_current->rsp = current_frame;
      g_current->state = TASK_READY;
      /* Preempted, not woken: this is the ordinary rotation, and it must not
       * claim the priority a task that was waiting for an event gets. */
      g_current->woken = 0;
      /* ...but it keeps its place in the rotation while it still has budget
       * left. Restamping ready_tick here made every involuntary preemption a
       * trip to the back of the queue: a client woken by a keystroke ran one
       * tick, was pushed out by another task's wake, then waited a whole
       * rotation (~31 ticks with five clients) for its next tick - four
       * rounds of that is the second-long keyboard lag. Only a task that
       * used up its slice loses its seniority. */
      /* ready_tick is restamped when a task is dispatched, so it already
       * means "ticks since this task last had the CPU". Rewriting it here
       * (or on any preemption) loses that and, together with the starvation
       * guard below, hands the CPU to whichever task became ready earliest
       * for ever. */
      if (g_current->pid == g_watch_pid) {
        sched_watch_note("pre", (UINT64)g_current->slice);
        /* Only a real request is worth a line: an ordinary trap
         * return consults the scheduler with nothing pending, and
         * printing that once per trap buried the lines that matter. */
        if (g_resched_why != 0u) {
          kputs("[SW] why=");
          kputs_hex(g_resched_why);
          kputs(" cur=");
          kputs(g_current->name);
          kputs("\n");
        }
      }
    } else if (g_current->state == TASK_BLOCKED) {
      /* A parked task still needs its frame saved - that frame holds the
       * rewound RIP a blocked syscall left behind, and it is the only way
       * back into the task when a message wakes it. */
      g_current->rsp = current_frame;
    }
    if (!g_need_resched && g_current->state != TASK_EXITED) {
      /* No switch after all: the task keeps the CPU, so it must keep its
       * RUNNING label too. The block above marked it READY before it knew
       * that, and leaving it that way put a task that is executing right now
       * into the picker's rotation: it counted as waiting (the "ready-seen"
       * probe fired for the running task, which is what made the last two
       * rounds chase a lost wake), its slice exhaustion stopped being
       * reported (the WHY_SLICE print lives in the RUNNING branch, so the
       * log showed why=0 on every line), and task_pick_next() could even
       * hand the CPU back to itself. */
      if (g_current->state == TASK_READY && g_current->rsp == (UINT64)(UINTN)current_frame) {
        g_current->state = TASK_RUNNING;
      }
      /* The task keeps the CPU, so this is the moment it goes back to user
       * mode: a signal that arrived while it was running is delivered now. */
      sched_deliver_signal(g_current, (trap_frame_t *)(UINTN)current_frame);
      return current_frame;
    }
  }
  {
    task_t *w = sched_find_pid(g_watch_pid);

    /* A watched task that is READY but keeps being passed over is the
     * rotation, not a lost wake: say so once per switch so the two can be
     * told apart in the log. */
    if (w != NULL && w->state == TASK_READY && g_watch_lines < 240u) {
      g_watch_lines++;
      kputs("[SW] ready-seen t=");
      kputs_hex(g_ticks);
      kputs(" rt=");
      kputs_hex(w->ready_tick);
      kputs("\n");
    }
  }
  g_need_resched = 0;
  g_resched_why = 0;

  /* Pick the next task and hand it any signal that is waiting for it,
   * before it runs a single instruction of its own code. A task whose
   * signal ends it is collected here and the next candidate is tried: a
   * task that was killed must never be entered. */
  next = NULL;
  for (UINT32 attempt = 0; attempt < SCHED_MAX_TASKS; attempt++) {
    task_t *candidate = task_pick_next();

    if (candidate == NULL) {
      break;
    }
    sched_deliver_signal(candidate, (trap_frame_t *)(UINTN)candidate->rsp);
    if (candidate->state != TASK_EXITED) {
      next = candidate;
      break;
    }
    /* The signal ended it before it ran: free the slot and try again. */
    if (g_reap == candidate) {
      g_reap = NULL;
    }
    task_reap(candidate);
  }
  if (next == NULL) {
    if (g_current != NULL && (g_current->state == TASK_EXITED ||
                              g_current->state == TASK_BLOCKED)) {
      /* The last runnable task just exited. Halting here would stop the
       * timer and with it the desktop; park in the kernel idle context
       * instead, where the tick keeps compositing and can start a new
       * process from the taskbar. */
      return sched_enter_kidle();
    }
    return current_frame; /* nothing else runnable: keep this frame */
  }

  /* Hand the outgoing task to the next trap only after the switch: until
   * then its ring-0 stack is the one this function is running on. */
  if (g_current != NULL && g_current->state == TASK_EXITED) {
    g_reap = g_current;
  }

  g_current = next;
  sched_user_fx = next->fx_state;
  next->state = TASK_RUNNING;
  next->dispatches++;
  g_switch_count++;
  if (next->pid == g_watch_pid) {
    g_watch_runs++;
    sched_watch_note("run", (UINT64)(g_switch_count - g_watch_sw0));
  }
  /* A task that lost the CPU mid-slice keeps the budget it had left: being
   * preempted by somebody else's wake is not the task's own turn ending, and
   * handing it a fresh slice on every redispatch would let one bursty client
   * take half a rotation each time it was picked. */
  if (next->slice == 0u) {
    next->slice = task_slice(next);
  }
  /* How long this task sat READY before it was dispatched. The WM reports
   * the worst of these next to the keystroke ladder. */
  {
    UINT32 lat = (UINT32)g_ticks - next->ready_tick;

    /* It is running now, so its wait is over: the starvation guard measures
     * "ticks since I last had the CPU", which is what makes the guard
     * bounded in both directions instead of pinning one oldest task. */
    next->ready_tick = (UINT32)g_ticks;
    if (lat > g_wlat_max) {
      g_wlat_max = lat;
      g_wlat_name = next->name;
    }
  }
  /* g_kidle_reported is deliberately not reset here: the entry dump is
   * counted per boot (see SCHED_KIDLE_REPORTS), not per dispatch. */

  /* A dozen lines is enough to see whether the timer is switching tasks
   * or the tasks are only switching themselves. */
  if (g_logged_switches < 12u) {
    g_logged_switches++;
    kputs("[SCHED] switch -> ");
    kputs(next->name);
    kputs("\n");
  }

  /* Keep both entry mechanisms aimed at the selected task before CR3
   * changes: IDT privilege transitions use TSS.RSP0, while syscall_entry
   * reads sys_kernel_rsp; the frame is then returned for iretq. */
  tss_set_rsp0(next->kstack_top);
  sys_kernel_rsp = next->kstack_top;
  vm_switch_cr3(next->cr3);
  /* %fs is a per-core register, so it has to follow the task: a Win32
   * process reads its TEB and its TLS slots through it, and the next task
   * would otherwise inherit the previous one's. */
  msr_write(MSR_FS_BASE, next->teb_va);
  return next->rsp;
}

/* A parked task whose deadline passed runs again with an error, so a
 * blocking receive can never wedge a process forever.
 *
 * A timeout is not an event. It used to be treated as one - woken = 1 and a
 * forced reschedule - and on a desktop where several clients poll their inbox
 * on a one-tick timer, some deadline expired on almost every tick. The tick
 * then always had a reason to switch, the running task never got to spend the
 * slice it was given, and the picker's starvation guard handed every switch to
 * whichever task had waited longest: seven tasks, one tick each, twenty-eight
 * ticks per rotation. A keystroke repaint needs four to six round trips, which
 * is the measured ~0.62 s between the WM waking a client and the client
 * answering. The expiry still makes the task READY here; the ordinary slice
 * arithmetic decides when it runs, and only a task that has nothing left to
 * run on (or no task at all) asks for the CPU back at once. The timer
 * worker is the exception: its one-tick sleep waits for an actual event. */
static UINT32 sched_expire_waiters(void) {
  UINT32 i;
  UINT32 expired = 0;

  for (i = 0; i < SCHED_MAX_TASKS; i++) {
    task_t *t = &g_tasks[i];

    if (t->state == TASK_READY && t->tick_worker) {
      /* A previous batch may have woken another task before SYS_SLEEP. */
      SCHED_WHY(WHY_WAKE);
    }
    if (t->state == TASK_BLOCKED && t->wait_timed &&
        (INT64)(g_ticks - t->wait_deadline) >= 0) {
      t->wait_err = IPC_ETIMEDOUT;
      t->wait_timed = 0;
      t->wait_deadline = 0;
      t->wait_port = 0;
      t->state = TASK_READY;
      t->ready_tick = (UINT32)g_ticks;
      /* SYS_SLEEP retries the syscall and consumes IPC_ETIMEDOUT. Never
       * wake port zero directly: it is shared by unrelated sleepers. */
      t->woken = t->tick_worker;
      if (t->tick_worker) {
        SCHED_WHY(WHY_WAKE);
      }
      expired++;
    }
  }
  return expired;
}

/* Compare unsigned distances so catch-up and a wrapped zero cannot skip
 * a maintenance interval. Only the latest state needs servicing. */
static int crossed(UINT64 last, UINT64 now, UINT64 target) {
  return target - last != 0u && target - last <= now - last;
}

static int period_due(UINT64 last, UINT64 now, UINT32 period) {
  return now < last || now - last >= period - last % period;
}

#if CONFIG_NOVUS_KLOG_SELFTEST
/* Deliberately reboots only a test image, after proving we read the actual
 * archived reboot record rather than just seeing a valid slot header. */
static void log_reboot_selftest(void) {
  static char previous[KLOG_SNAPSHOT_CAP];
  static const char marker[] = "[info] [POWER] reboot requested";
  char report[] = "[KLOG-TEST] previous generation 0";
  UINT32 n = klog_store_previous(previous, sizeof(previous));
  UINT64 generation = klog_store_previous_generation();
  int found = 0;

  for (UINT32 i = 0u; i + sizeof(marker) <= n; i++) {
    if ((i == 0u || previous[i - 1u] == '\n') &&
        memcmp(previous + i, marker, sizeof(marker) - 1u) == 0 &&
        previous[i + sizeof(marker) - 1u] == '\n') found = 1;
  }
  if (generation > 2u || (generation == 0u ? n != 0u : !found)) {
    klog_emit(KLOG_ERR, "[KLOG-TEST] FAIL: previous boot record");
    return;
  }
  report[sizeof(report) - 2u] = (char)('0' + generation);
  klog_emit(KLOG_INFO, report);
  klog_emit(KLOG_INFO, generation == 0u ? "[KLOG-TEST] previous empty"
                                       : "[KLOG-TEST] previous boot readable");
  klog_emit(KLOG_DEBUG, "[KLOG-TEST] debug marker must be absent");
  power_reboot();
}
#endif

/* One queue entry covers all ticks until the worker drains it. In particular,
 * a long disk read must not leave hundreds of stale compositor frames. */
static void work_tick(void *arg) {
  UINT64 last = g_last_work_tick;
  UINT64 now = g_ticks;

  (void)arg;
  g_last_work_tick = now;
  g_tick_queued = 0;
  if (!g_clock_started || period_due(last, now, CLOCK_TICKS_PER_SEC)) {
    (void)clock_refresh_realtime();
    g_clock_started = 1;
  }
  /* Hidden-sequence timeout, independent of the WM configuration. */
  bsod_hotkey_tick();
#if CONFIG_NOVUS_WM
  /* M6: Novus-WM drives the whole desktop from the tick - input routing,
   * the IPC server queue and the compositor. M5's nd_demo_tick() is what
   * runs instead when the window manager is configured out. */
  nwm_tick();
  /* M8: the sysinfo service shares the tick with the WM. */
  sysinfo_tick();
  /* M10: drain network receive queues and run DHCP/ICMP/TCP timers. Bounded work
   * per tick - eight frames and a handful of timers. */
  net_tick();
  /* Update daemon: rate-limited state machine / journal replay. Bounded,
   * sampled every NOVU_TICK_INTERVAL ticks. */
  novu_service_tick((UINT32)g_ticks);
#elif CONFIG_NOVUS_DISPLAY
  /* M5: NovusDisplay shares the tick. Input is decoded from the IRQ queue
   * and at most one damage rectangle is repainted per event, so the cost
   * stays bounded and the scheduler's own work is unaffected. */
  nd_demo_tick();
  mountcfg_poll();
#endif
  apps_service_deferred();
  power_shutdown_tick();
#ifndef NOVUS_HOSTED_BUILD
  /* Temp/cache cleanup: one cheap due check per work-queue drain; the
   * bounded scan runs in this task context only when the configured
   * interval elapses. */
  temp_clean_tick();
#endif
  if (period_due(last, now, CLOCK_TICKS_PER_SEC)) {
    sched_log_checkpoint(0);
#if CONFIG_NOVUS_KLOG_SELFTEST
    static int log_test_ran;
    if (!log_test_ran) {
      log_test_ran = 1;
      log_reboot_selftest();
    }
#endif
    blkdev_idle_sweep(0);
  }

  /* One-shot port table dump three seconds in: by then every service and
   * window exists, and any "[IPC] full target=0x…" line above can be
   * resolved against the names in it. */
  if (crossed(last, now, 300u) || crossed(last, now, 1200u)) {
    const ipc_stats_t *st;

    ipc_dump_ports();
    st = ipc_stats();
    kputs("[IPC] stats @");
    kputs_hex(g_ticks);
    kputs(" ticks: sent=");
    kputs_hex(st->sent);
    kputs(" delivered=");
    kputs_hex(st->delivered);
    kputs(" dropped=");
    kputs_hex(st->dropped);
    kputs(" bad=");
    kputs_hex(st->bad);
    /* Parked-and-already-answered (a lost wakeup), and parked past the
     * deadline with the reply queued. Both are a "slow key/compose" from the
     * user's side, so they get their own columns. */
    kputs(" rescue=");
    kputs_hex(st->rescue);
    kputs(" late=");
    kputs_hex(st->late);
    kputs("\n");
  }

  /* Reap tasks that were killed while they were not the running one:
   * their pages are still mapped and their slot is still taken. Doing it
   * here is safe - this runs on the current task's stack, with its CR3. */
  if (period_due(last, now, 40u)) {
    UINT32 i;

    for (i = 0; i < SCHED_MAX_TASKS; i++) {
      if (g_tasks[i].state == TASK_EXITED && &g_tasks[i] != g_current &&
          &g_tasks[i] != g_reap) {
        task_reap(&g_tasks[i]);
      }
    }
    /* Children nobody ever collected would hold their slots for good.
     * The grace period ends that. */
    sched_reap_zombies();
  }

  if (period_due(last, now, 40u) && !serial_is_quiet()) {
    kputs("[SCHED] ticks=");
    kputs_hex(now);
    kputs(" lost=");
    kputs_hex(g_lost_ticks);
    kputs(" wlat=");
    kputs_hex(g_wlat_max);
    kputs(" wltask=");
    kputs(g_wlat_name);
    kputs("\n");
    g_wlat_max = 0;
  }
  /* M8: if the fallback task ever dies, bring it back. It is the safety
   * net behind the safety net - the kernel idle context covers the case
   * where this fails as well. */
  if (period_due(last, now, 200u) && !task_name_alive("idle")) {
    kputs("[SCHED] idle task missing, recreating\n");
    (void)nuc_create_idle();
  }
}

void sched_tick(void) {
  /* B-55: one core is on the blue screen. Park the others here instead of
   * letting them schedule on a machine that has already stopped - they would
   * keep touching devices the panicking core was mid-transfer with. */
  if (kpanic_raised()) {
    for (;;) {
      cpu_halt();
    }
  }
#if CONFIG_NOVUS_IRQ
  irq_tick_account();
#endif
  /* 15-4 (完成度总表): the ACPI power button. The SCI line through the
   * IOAPIC is this kernel's first external-line user and is still being
   * proven out; the polled fallback runs here, in timer context, every
   * 50 ticks, self-rate-limited in power.c. */
  power_button_poll();
  /* Count the delivered interrupt once. Advance the phase by whole periods,
   * not to the latest sample: alternating late/early IRQs must not create
   * lost ticks. The monotonic source is independent of wall-clock steps.
   * Recover even seconds-long stalls in O(1), without replaying callbacks. */
  UINT64 last = g_ticks;
  UINT64 now = clock_monotonic_ns();
  UINT64 advance = 1u;

  if (!g_have_tick || (INT64)(now - g_last_tick_ns) <= 0) {
    g_last_tick_ns = now;
    g_have_tick = 1;
  } else {
    UINT64 elapsed = now - g_last_tick_ns;

    if (elapsed >= SCHED_TICK_NS) {
      advance = elapsed / SCHED_TICK_NS;
    }
    g_last_tick_ns += advance * SCHED_TICK_NS;
  }
  g_ticks += advance;
  g_lost_ticks += advance - 1u;
  /* A deadline that just passed makes its task READY; it does not by itself
   * justify taking the CPU away from a task that still has slice left. */
  if (sched_expire_waiters() != 0u &&
      (g_current == NULL || g_current->slice == 0u)) {
    SCHED_WHY(WHY_EXPIRE);
  }

  if (g_current != NULL) {
    task_charge_tick(g_current);
    if (g_current->pid == g_watch_pid) {
      g_watch_cpu++;
    }
  } else if (g_sched_started) {
    SCHED_WHY(WHY_KIDLE);
  }

  /* The boot menu enables IRQs before the desktop or queue is ready. */
  if (g_sched_started && !g_tick_queued) {
    g_tick_queued = workqueue_push(work_tick, NULL, "tick") == 0;
  }

  /* B-35: the console's own ten-tick clock. Everything above prints through
   * serial_putc(), so before this the post-budget pending ring only moved when
   * some other writer happened to call in - and every periodic writer is gated
   * on !serial_is_quiet(), so a muted console had no writer left and the log
   * stopped growing altogether (measured: 70 bytes a minute on a live desktop).
   * Sixteen bytes per call bounds the interrupt-context cost. */
  if (period_due(last, g_ticks, 10u)) {
    serial_trickle_tick();
  }
}

/* The pid of the init task: the parent every orphan is reparented to. */
static UINT64 sched_init_pid_cached;

/* Find the init task by name. It is created once at boot; the lookup is
 * cached because it happens on every task exit. */
/* exec replaces the running task's image in place.
 *
 * The pid, the identity, the capabilities and the descriptors stay: those
 * belong to the *process*, and a process that execs is still the same
 * process. Everything that belongs to the image goes: the pages, the
 * instruction pointer, the stack, the FPU state and the signal
 * dispositions (a program that installed a handler must not inherit it
 * into the next one).
 *
 * The old space cannot be freed while its PML4 is the one this CPU is
 * running on, so the kernel CR3 is installed for the swap. */
int sched_exec_current(trap_frame_t *frame, const char *path) {
  task_t *t = g_current;
  static UINT8 image[262144u];
  vfs_fs_t *fs;
  UINT32    ino;
  UINT64    size = 0u;
  INT64     n;
  vm_space_t fresh;
  vm_space_t old;
  UINT64     entry = 0u;
  UINT64     rsp = 0u;
  int        rc;

  if (t == NULL || frame == NULL || path == NULL || path[0] == '\0') {
    return -(int)SVC_EINVAL;
  }
  fs = vfs_root();
  if (fs == NULL || fs->lookup == NULL || fs->read == NULL ||
      fs->stat == NULL) {
    return -(int)SVC_ENOTSUP;
  }
  ino = vfs_lookup_path(fs, path);
  if (ino == 0u || fs->stat(fs, ino, &size, 0) != 0 || size == 0u ||
      size > (UINT64)sizeof(image)) {
    return -(int)SVC_ENOENT;
  }
  n = fs->read(fs, ino, 0, image, (UINT32)size);
  if (n != (INT64)size) {
    return -(int)SVC_EIO;
  }
  rc = nuc_exec_image(image, size, t->name, &fresh, &entry, &rsp);
  if (rc != 0) {
    return -(int)SVC_ENOEXEC;
  }

  old = t->space;
  vm_switch_cr3(mm_kernel_cr3());
  if (old.pml4_phys != 0u) {
    (void)vm_space_free(&old);
  }
  t->space = fresh;
  t->cr3 = fresh.pml4_phys;
  vm_switch_cr3(t->cr3);

  /* Same kernel stack, same task slot: only the image the task returns
   * to changes. */
  t->slice = task_slice(t);
  signal_reset(&t->sig);
  /* Descriptors do not survive exec, and for a thread that means the whole
   * program's table - not the private array this task never used. */
  {
    task_t *ftab = task_fd_table(t);

    if (ftab != NULL) {
      memset(ftab->fd, 0, sizeof(ftab->fd));
      memset(ftab->fd_state, 0, sizeof(ftab->fd_state));
    }
  }
  memset(frame, 0, sizeof(*frame));
  frame->rip = entry;
  frame->cs = (t->abi == TASK_ABI_WOW32) ? GDT_SEL_UCODE32 : GDT_SEL_UCODE;
  frame->rflags = 0x202u;
  frame->rsp = rsp;
  frame->ss = GDT_SEL_UDATA;
  t->rsp = (UINT64)(UINTN)frame;
  return 0;
}

UINT64 sched_init_pid(void) {
  task_t *init_task;

  if (sched_init_pid_cached != 0u) {
    return sched_init_pid_cached;
  }
  init_task = sched_find_name("init");
  if (init_task != NULL) {
    sched_init_pid_cached = init_task->pid;
  }
  return sched_init_pid_cached;
}

static void report_exit(task_t *t) {
  for (UINT32 i = 0; i < SCHED_MAX_TASKS; i++) {
    task_t *other = &g_tasks[i];

    if (other->state == TASK_FREE) continue;
    if (t->waitable && other->pid == t->ppid &&
        other->state == TASK_BLOCKED &&
        (other->wait_child == t->pid || other->wait_any)) {
      trap_frame_t *saved = (trap_frame_t *)(UINTN)other->rsp;

      /* waitpid() wants the pid of the child it collected; the older
       * wait() wants the exit status itself. The parent says which. */
      saved->rax = other->wait_want_pid ? (UINT64)t->pid
                                        : (UINT64)(UINT32)t->exit_code;
      other->wait_exit_code = (UINT32)t->exit_code;
      if (other->wait_status_ptr != 0u) {
        INT64 status = (INT64)(UINT32)t->exit_code;

        (void)user_copy(other->cr3, other->wait_status_ptr, &status,
                        sizeof(status), 1);
      }
      other->wait_child = 0;
      other->wait_any = 0;
      other->wait_status_ptr = 0;
      other->state = TASK_READY;
      other->ready_tick = (UINT32)g_ticks;
      other->woken = 1;
      t->waitable = 0;
    }
    if (other->waitable && other->ppid == t->pid) {
      /* This child has just lost its parent. There is nobody left to
       * collect its exit status, so it is reparented to the init task -
       * a task that actually waits for orphans - instead of being left
       * behind with a dead parent's pid on it. */
      UINT64 init_pid = sched_init_pid();

      g_orphans_reparented++;
      if (init_pid != 0u && init_pid != other->pid) {
        other->ppid = init_pid;
        /* The init task collects the orphan with waitpid(-1). */
        other->waitable = 1;
      } else {
        /* No init task: the kernel takes custody and reclaims the slot
         * itself. */
        other->ppid = 0;
        other->waitable = 0;
      }
      if (other->state == TASK_EXITED && other != g_reap) {
        task_reap(other);
      }
    }
  }
}

/* Collect the children nobody asked for.
 *
 * A child that exits and whose parent never waits for it is a zombie: it
 * has no pages left, but it still holds a slot in the task table. Ten of
 * those and the table is full, and the next program cannot start.
 *
 * Two things end a zombie's life: the parent comes round for it, or the
 * grace period expires. The period is two seconds, which is long enough
 * for a parent that is busy and short enough that a parent that died or
 * does not care cannot fill the table. */
static void sched_reap_zombies(void) {
  UINT64 now = g_ticks;

  for (UINT32 i = 0; i < SCHED_MAX_TASKS; i++) {
    task_t *child = &g_tasks[i];

    if (child->state != TASK_EXITED || !child->waitable) {
      continue;
    }
    if (child == g_current || child == g_reap) {
      continue;
    }
    if (child->zombie_since == 0u) {
      child->zombie_since = now;
      continue;
    }
    if (now - child->zombie_since < SCHED_ZOMBIE_GRACE_TICKS) {
      continue;
    }
    /* The parent is gone or is never coming: take the status back. */
    child->waitable = 0;
    g_zombies_reaped++;
    task_reap(child);
  }
}

static void exit_resources(task_t *t) {
  /* A live thread keeps the program's descriptors: hand the table over before
   * this slot is cleared, or the threads would go on reading a table whose
   * owner has gone. A thread exiting on its own owns nothing here - its
   * fd[]/fd_state[] are unused, and clearing them touches no one else. */
  sched_fd_handoff(t);
  memset(t->fd, 0, sizeof(t->fd));
  memset(t->fd_state, 0, sizeof(t->fd_state));
  ipc_owner_exit(t->pid);
#if CONFIG_NOVUS_DWM
  vidmem_owner_exit(t->pid);
  crtc_owner_exit(t->pid);
#endif
#if CONFIG_NOVUS_WIN32
  if (t->abi == TASK_ABI_WIN32 || t->abi == TASK_ABI_WOW32) {
    win32_owner_exit(t->pid);
  }
#endif
  report_exit(t);
}

/* Deliver a pending signal to a task that is about to run.
 *
 * The frame the task is about to enter is rewritten so that the handler
 * runs first; the frame the signal interrupted is kept, and the handler's
 * return to the trampoline address puts it back. A signal whose default
 * action is to end the task ends it here - this is the one place where
 * the scheduler knows the task is not going to run again. */
static void sched_deliver_signal(task_t *t, trap_frame_t *f) {
  UINT32 sig = 0;
  int    action;

  if (t == NULL || f == NULL) {
    return;
  }
  action = signal_deliver(&t->sig, f, t->cr3, &sig);
  if (action != SIGNAL_TERMINATE) {
    return;
  }
  if (t == g_current) {
    sched_exit_current(-(int)sig);
    return;
  }
  /* Another task: it is not running, so its state and its resources are
   * retired here and the sweep collects the slot. */
  t->state = TASK_EXITED;
  t->exit_code = -(int)sig;
  t->foreground = 0;
  g_exit_count++;
  exit_resources(t);
}

void sched_exit_current(int code) {
  if (g_current == NULL) {
    return;
  }
  g_current->state = TASK_EXITED;
  g_current->foreground = 0;
  g_current->exit_code = code;
  g_exit_count++;
  SCHED_WHY(WHY_EXIT);
  exit_resources(g_current);
  /* A task parked on this task's inbox must fail fast instead of waiting
   * for the full receive timeout; sched_kill() does the same. */
  sched_wake_port(g_current->pid);

  kputs("[SCHED] task ");
  kputs(code == -1 ? "(faulted)" : g_current->name);
  kputs(" exited with code ");
  kputs_hex((UINT64)(UINT32)code);
  kputs("\n");
}

void sched_yield(void) {
  if (g_current != NULL) {
    g_current->slice = 0;
  }
  SCHED_WHY(WHY_YIELD);
}

/* B-34: the idle task's program is `mov $SYS_YIELD, %eax; syscall; jmp $-9`,
 * an endless yield. When it is the only task that can run, the yield is
 * answered by the scheduler picking it again, so the core runs a ring-3 /
 * ring-0 ping-pong at full speed for the whole session: 100 % CPU, the fan
 * on the laptop, and an IPC storm from every client that gets a slice out
 * of it (measured: 303 383 queue-full drops in 9 s). Parking the idle task
 * until the next timer tick hands the CPU to the kernel idle context
 * (sti; hlt), which is what a desktop is supposed to do when nobody has
 * anything to do. */
int sched_yield_is_idle_only(void) {
  UINT32      i;
  const char *n;

  if (g_current == NULL) {
    return 0;
  }
  n = g_current->name;
  if (!(n[0] == 'i' && n[1] == 'd' && n[2] == 'l' && n[3] == 'e' &&
        n[4] == '\0')) {
    return 0;
  }
  for (i = 0; i < SCHED_MAX_TASKS; i++) {
    if (&g_tasks[i] != g_current && g_tasks[i].state == TASK_READY) {
      return 0;
    }
  }
  return 1;
}

void sched_park(UINT64 port, UINT32 timeout_ticks) {
  if (irqctx_active()) {
    irqctx_violation("sched_park");
    return;
  }
  if (g_current == NULL) {
    return;
  }
  /* IPC sent by a batch can switch the worker out before its SYS_SLEEP.
   * If the next tick already posted work, complete that sleep on retry
   * instead of losing a wake or draining the queue in interrupt context. */
  if (g_current->tick_worker && port == 0u && timeout_ticks == 1u &&
      g_tick_queued) {
    g_current->wait_err = IPC_ETIMEDOUT;
    return;
  }
  g_current->wait_port = port;
  g_current->wait_timed = timeout_ticks != 0u;
  g_current->wait_deadline = (timeout_ticks != 0u) ? g_ticks + timeout_ticks : 0;
  g_current->wait_err = 0;
  g_current->state = TASK_BLOCKED;
  SCHED_WHY(WHY_PARK);
  if (g_current->pid == g_watch_pid) {
    sched_watch_note("park", port);
  }
  if (g_current->tick_worker) {
    return; /* work_tick already schedules the disk sweep */
  }
  /* Parking on IPC is as close to "nothing to do" as this scheduler gets
   * while a desktop task still exists - the idle loop below is only
   * reached once no task is runnable at all. Both call the same sweep,
   * which is a couple of integer comparisons until a disk has actually
   * been quiet for the whole timeout. */
  blkdev_idle_sweep(0);
}

void sched_wake_port(UINT64 port) {
  UINT32 i;
  UINT32 hit = 0;

  for (i = 0; i < SCHED_MAX_TASKS; i++) {
    task_t *t = &g_tasks[i];

    if (t->state == TASK_BLOCKED && t->wait_child == 0u &&
        t->wait_port == port) {
      t->wait_port = 0;
      t->wait_timed = 0;
      t->wait_deadline = 0;
      t->state = TASK_READY;
      t->ready_tick = (UINT32)g_ticks;
      t->woken = 1;
      /* Time spent blocked is not time spent running: the event that woke
       * the task is the reason it has work to do, and charging that work to
       * whatever was left of the slice from before the park cut a repaint
       * short after a single tick (measured: 96-tick keystroke lag). */
      t->slice = task_slice(t);
      SCHED_WHY(WHY_WAKE);
      hit = 1;
      if (t->pid == g_watch_pid) {
        sched_watch_note("wake", port);
      }
    }
  }
  /* A message nobody was waiting for is normal (the client had not parked
   * yet) and the receiver picks it up on its next receive. A message sent to
   * a port whose owner *is* parked on something else is not: the owner then
   * sits on the old park until its deadline, which is the difference between
   * "the client repaints at once" and "the client repaints a second later".
   * Name the mismatch instead of leaving it to be guessed from latency. */
  if (hit == 0u && g_wake_miss < 16u) {
    for (i = 0; i < SCHED_MAX_TASKS; i++) {
      task_t *t = &g_tasks[i];

      /* The inbox of a task is its pid, so this is the owner the sender
       * meant. Only a parked-on-something-else owner is a defect; a busy
       * owner simply drains the queue itself on its next receive. */
      if (t->pid == port && t->state == TASK_BLOCKED && t->wait_port != 0u) {
        g_wake_miss++;
        kputs("[SCHED] wake miss port=");
        kputs_hex(port);
        kputs(" waiter=");
        kputs(t->name);
        kputs(" on=");
        kputs_hex(t->wait_port);
        kputs("\n");
        break;
      }
    }
  }
}

UINT64 sched_ticks(void) { return g_ticks; }
UINT64 sched_lost_ticks(void) { return g_lost_ticks; }

void sched_monitor_cpu(UINT64 *total_ticks, UINT64 *busy_ticks,
                       UINT64 *core_busy, UINT32 max_cores) {
  UINT32 i;

  if (total_ticks != NULL) {
    *total_ticks = g_ticks;
  }
  if (busy_ticks != NULL) {
    *busy_ticks = g_busy_ticks;
  }
  if (core_busy != NULL) {
    for (i = 0; i < max_cores; i++) {
      core_busy[i] = (i < SCHED_MONITOR_CPUS) ? g_core_busy[i] : 0u;
    }
  }
}

/* Task by name, for the M8 launcher: refusing a second copy of an
 * application is a name lookup, and names are what the file manager and
 * the task manager show. Exited tasks are skipped. */
/* Tasks the scheduler owns: killing them would take the desktop
 * down with the process, so the service refuses instead. */
static int task_is_vital(const task_t *t) {
  const char *a = t->name;
  const char *b = "idle";

  if (t->tick_worker) {
    return 1;
  }

  while (*a != '\0' && *a == *b) {
    a++;
    b++;
  }
  if (*a == '\0' && *b == '\0') {
    return 1;
  }
  a = t->name;
  b = "session";
  while (*a != '\0' && *a == *b) {
    a++;
    b++;
  }
  if (*a == '\0' && *b == '\0') {
    return 1;
  }
  a = t->name;
  b = "spin";
  while (*a != '\0' && *a == *b) {
    a++;
    b++;
  }
  return *a == '\0' && *b == '\0';
}

/* End a task from outside (M9 settings panel). 0 = gone, -1 = no such
 * task, -2 = refused, -3 = it was already on its way out.
 *
 * The task is not reaped here: that has to happen from another task's
 * stack with another CR3, which is what the sweep in sched_tick() is
 * for. Marking it EXITED is enough to make every other path ignore it. */
int sched_kill(UINT64 pid) {
  task_t *t = NULL;
  UINT32  i;

  for (i = 0; i < SCHED_MAX_TASKS; i++) {
    if (g_tasks[i].state != TASK_FREE && g_tasks[i].pid == pid) {
      t = &g_tasks[i];
      break;
    }
  }

  if (t == NULL) {
    return -1;
  }
  if (task_is_vital(t)) {
    return -2;
  }
  if (t->state == TASK_EXITED) {
    return -3;
  }
  t->state = TASK_EXITED;
  t->foreground = 0;
  t->exit_code = -1;
  g_exit_count++;
  SCHED_WHY(WHY_KILL);
  /* Same cleanup as a self-exit: its inbox and named ports go, its
   * waiters are woken so they fail fast instead of timing out, and the
   * WM closes its windows on the next tick (owner gone). */
  exit_resources(t);
  sched_wake_port(pid);
  /* Reap now when it is not the running task: this runs in the timer tick
   * with the current task's CR3, which is exactly what task_reap() needs.
   * Leaving it to the sweep would keep the slot busy for up to 40 ticks and
   * a "start it again" click right after the kill would fail with "no free
   * task slot". */
  if (t != g_current) {
    task_reap(t);
  }

  kputs("[SCHED] task ");
  kputs(t->name);
  kputs(" killed (pid ");
  kputs_hex(pid);
  kputs(")\n");
  return 0;
}

task_t *sched_find_name(const char *name) {
  UINT32 i;

  for (i = 0; i < SCHED_MAX_TASKS; i++) {
    const char *a = g_tasks[i].name;
    const char *b = name;

    if (g_tasks[i].state == TASK_FREE || g_tasks[i].state == TASK_EXITED) {
      continue;
    }
    while (*a != '\0' && *a == *b) {
      a++;
      b++;
    }
    if (*a == '\0' && *b == '\0') {
      return &g_tasks[i];
    }
  }
  return NULL;
}

task_t *sched_find_pid(UINT64 pid) {
  UINT32 i;

  for (i = 0; i < SCHED_MAX_TASKS; i++) {
    /* EXITED counts as gone: the WM closes its windows one tick earlier
     * and nothing can address it any more. sched_kill() does its own raw
     * lookup so it can still answer "already exiting". */
    if (g_tasks[i].state != TASK_FREE && g_tasks[i].state != TASK_EXITED &&
        g_tasks[i].pid == pid) {
      return &g_tasks[i];
    }
  }
  return NULL;
}

task_t *sched_current(void) { return g_current; }

int sched_set_foreground(UINT64 pid) {
  task_t *target = NULL;
  UINT32 index;

  if (pid != SCHED_FOREGROUND_NONE) {
    target = sched_find_pid(pid);
    if (target == NULL) {
      return -1;
    }
  }
  for (index = 0; index < SCHED_MAX_TASKS; index++) {
    task_t *task = &g_tasks[index];
    UINT8 foreground = (UINT8)(task == target);

    if (task->state != TASK_FREE && task->state != TASK_EXITED &&
        task->foreground != foreground) {
      task->foreground = foreground;
      task->slice = task_slice(task);
    }
  }
  return 0;
}

UINT32 sched_perf_mode(void) { return g_sched_mode; }
UINT32 sched_base_slice(void) { return g_sched_base_slice; }

int sched_perf_set_mode(UINT32 mode) {
  UINT32 i;

  if (mode > TUNE_MODE_THROUGHPUT) {
    return -2;
  }
  g_sched_mode = mode;
  g_sched_base_slice = mode == TUNE_MODE_LATENCY ? 2u
                    : mode == TUNE_MODE_THROUGHPUT ? 8u
                                                   : SCHED_SLICE_TICKS;
  /* Recharge every live task so the new mode takes effect within one tick
   * instead of waiting for each task's current slice to run out. */
  for (i = 0; i < SCHED_MAX_TASKS; i++) {
    task_t *t = &g_tasks[i];

    if (t->state != TASK_FREE && t->state != TASK_EXITED) {
      t->slice = task_slice(t);
    }
  }
  return 0;
}

int sched_tune_apply(UINT64 pid, UINT32 id, UINT32 value) {
  task_t *t;

  if (id == TUNE_ID_MODE) {
    return sched_perf_set_mode(value);
  }
  if (pid == 0u) {
    return -2;
  }
  t = sched_find_pid(pid);
  if (t == NULL) {
    return -1;
  }
  switch (id) {
  case TUNE_ID_PRIO:
    if (value > TUNE_PRIO_HIGH) {
      return -2;
    }
    t->sched_prio = (UINT8)value;
    t->slice = task_slice(t);
    if (t->state == TASK_READY) {
      t->woken = 1u;
    }
    g_need_resched = 1;
    return 0;
  case TUNE_ID_SLICE:
    if (value > TUNE_SLICE_MAX) {
      return -2;
    }
    t->slice_req = value;
    t->slice = task_slice(t);
    return 0;
  case TUNE_ID_RESET:
    t->sched_prio = TUNE_PRIO_NORMAL;
    t->slice_req = TUNE_SLICE_AUTO;
    t->slice = task_slice(t);
    return 0;
  default:
    return -2;
  }
}

int sched_tune_info(UINT64 pid, UINT32 *prio, UINT32 *slice_cfg,
                    UINT32 *slice_eff, UINT32 *dispatches, UINT32 *ticks) {
  task_t *t;

  if (pid == 0u) {
    return -2;
  }
  t = sched_find_pid(pid);
  if (t == NULL) {
    return -1;
  }
  if (prio != NULL) {
    *prio = t->sched_prio;
  }
  if (slice_cfg != NULL) {
    *slice_cfg = t->slice_req;
  }
  if (slice_eff != NULL) {
    *slice_eff = task_slice(t);
  }
  if (dispatches != NULL) {
    *dispatches = t->dispatches;
  }
  if (ticks != NULL) {
    *ticks = t->ticks;
  }
  return 0;
}

int sched_selftest(void) {
  task_t *front = &g_tasks[0];
  task_t *back = &g_tasks[1];
  UINT32 elapsed;
  UINT32 saved_hint = g_pick_hint;
  int saved_resched = g_need_resched;
  int pass = 1;

  for (elapsed = 0; elapsed < SCHED_MAX_TASKS; elapsed++) {
    if (g_tasks[elapsed].state != TASK_FREE) {
      return 0;
    }
  }
  front->pid = 100u;
  back->pid = 101u;
  front->state = back->state = TASK_READY;
  front->sched_prio = back->sched_prio = TUNE_PRIO_NORMAL;
  front->slice_req = back->slice_req = 0u;
  front->slice = back->slice = SCHED_SLICE_TICKS;
  pass &= sched_set_foreground(front->pid) == 0;
  pass &= front->slice == 8u && back->slice == 4u;
  task_charge_tick(front);
  pass &= sched_set_foreground(front->pid) == 0 && front->slice == 7u;
  pass &= sched_set_foreground(102u) == -1 && front->foreground;
  pass &= sched_set_foreground(back->pid) == 0;
  pass &= front->slice == 4u && !front->foreground && back->slice == 8u;
  pass &= sched_set_foreground(SCHED_FOREGROUND_NONE) == 0;
  pass &= front->slice == 4u && back->slice == 4u;
  /* Tuning slices: class weights, explicit override and global mode. */
  front->sched_prio = TUNE_PRIO_HIGH;
  pass &= task_slice(front) == 8u;
  front->sched_prio = TUNE_PRIO_IDLE;
  pass &= task_slice(front) == 1u;
  front->slice_req = 7u;
  pass &= task_slice(front) == 7u;
  front->slice_req = 0u;
  front->sched_prio = TUNE_PRIO_NORMAL;
  g_sched_base_slice = 2u;
  pass &= task_slice(front) == 2u;
  g_sched_base_slice = SCHED_SLICE_TICKS;
  (void)sched_set_foreground(front->pid);
  front->ticks = back->ticks = 0;
  g_pick_hint = 0;
  for (elapsed = 0; elapsed < 120u;) {
    task_t *next = task_pick_next();

    if (next == NULL) {
      pass = 0;
      break;
    }
    next->slice = task_slice(next);
    while (next->slice != 0u && elapsed < 120u) {
      task_charge_tick(next);
      elapsed++;
    }
  }
  pass &= front->ticks == 80u && back->ticks == 40u;
  memset(front, 0, sizeof(*front));
  memset(back, 0, sizeof(*back));
  g_pick_hint = saved_hint;
  g_need_resched = saved_resched;
  kputs(pass ? "[SCHED] foreground selftest: PASS (80:40 ticks)\n"
             : "[SCHED] foreground selftest: FAIL\n");
  return pass;
}

UINT32 sched_exit_count(void) { return g_exit_count; }

void sched_start(void) {
  task_t *first = task_pick_next();

  if (first == NULL) {
    kputs("[SCHED] no task to run\n");
    for (;;) {
      cpu_halt();
    }
  }
  g_current = first;
  sched_user_fx = first->fx_state;
  g_last_work_tick = g_ticks;
  g_sched_started = 1; /* per-tick subsystem hooks are now safe to run */
  first->state = TASK_RUNNING;
  first->slice = task_slice(first);
  tss_set_rsp0(first->kstack_top);
  sys_kernel_rsp = first->kstack_top;
  vm_switch_cr3(first->cr3);
  msr_write(MSR_FS_BASE, first->teb_va);

  kputs("[SCHED] entering ring 3: ");
  kputs(first->name);
  kputs("\n");
  sched_enter(first->rsp);
}

/* ---- introspection (M8 task manager) ---------------------------------- */

_Static_assert(sizeof(sched_process_info_t) == 40u, "process list ABI");

UINT32 sched_process_list(sched_process_info_t *out, UINT32 cap) {
  UINT32 i;
  UINT32 count = 0;
  UINT64 flags;

  if (out == NULL || cap == 0u) return 0u;
  flags = irq_save();
  for (i = 0; i < SCHED_MAX_TASKS && count < cap; i++) {
    const task_t *t = &g_tasks[i];
    if (t->state == TASK_FREE) continue;
    out[count].pid = t->pid;
    out[count].ppid = t->ppid;
    out[count].state = (UINT64)t->state;
    memcpy(out[count].name, t->name, sizeof(out[count].name));
    count++;
  }
  irq_restore(flags);
  return count;
}

UINT32 sched_task_count(void) { return SCHED_MAX_TASKS; }

/* The counters the acceptance evidence is built from. Every one of them
 * answers a claim that used to be an assertion. */
UINT32 sched_live_count(void) {
  UINT32 live = 0;

  for (UINT32 i = 0; i < SCHED_MAX_TASKS; i++) {
    if (g_tasks[i].state != TASK_FREE && g_tasks[i].state != TASK_EXITED) {
      live++;
    }
  }
  return live;
}

UINT32 sched_zombie_count(void) {
  UINT32 zombies = 0;

  for (UINT32 i = 0; i < SCHED_MAX_TASKS; i++) {
    if (g_tasks[i].state == TASK_EXITED && g_tasks[i].waitable) {
      zombies++;
    }
  }
  return zombies;
}

UINT32 sched_orphan_count(void) {
  UINT32 orphans = 0;

  for (UINT32 i = 0; i < SCHED_MAX_TASKS; i++) {
    if (g_tasks[i].state == TASK_FREE || g_tasks[i].state == TASK_EXITED) {
      continue;
    }
    if (g_tasks[i].ppid != 0u && sched_find_pid(g_tasks[i].ppid) == NULL) {
      orphans++;
    }
  }
  return orphans;
}

UINT32 sched_thread_count(void) {
  UINT32 threads = 0;

  for (UINT32 i = 0; i < SCHED_MAX_TASKS; i++) {
    if (g_tasks[i].state != TASK_FREE && g_tasks[i].is_thread) {
      threads++;
    }
  }
  return threads;
}

UINT32 sched_zombies_reaped(void) { return g_zombies_reaped; }
UINT32 sched_orphans_reparented(void) { return g_orphans_reparented; }
UINT32 sched_reap_failures(void) { return g_reap_failures; }
UINT32 sched_task_capacity(void) { return SCHED_MAX_TASKS; }

UINT32 sched_task_used(void) {
  UINT32 used = 0;

  for (UINT32 i = 0; i < SCHED_MAX_TASKS; i++) {
    if (g_tasks[i].state != TASK_FREE) {
      used++;
    }
  }
  return used;
}

int sched_task_info2(UINT32 idx, sched_info2_t *out) {
  task_t *t;

  if (out == 0 || idx >= SCHED_MAX_TASKS) {
    return -1;
  }
  t = &g_tasks[idx];
  if (t->state == TASK_FREE) {
    return -1;
  }
  out->pid = (UINT32)t->pid;
  out->ppid = (UINT32)t->ppid;
  out->cpu_ticks = t->ticks;
  out->mem_pages = vm_space_pages(&t->space);
  out->disk_kb = (UINT32)(t->disk_bytes / 1024u);
  out->net_rx_kb = (UINT32)(t->net_rx_bytes / 1024u);
  out->net_tx_kb = (UINT32)(t->net_tx_bytes / 1024u);
  out->state = (UINT8)t->state;
  out->prio = (UINT8)(t->slice != 0u ? t->slice : 0u);
  {
    UINT32 i;

    for (i = 0; i < sizeof(out->name) - 1u && i < sizeof(t->name) - 1u &&
                    t->name[i] != '\0';
         i++) {
      out->name[i] = t->name[i];
    }
    out->name[i] = '\0';
  }
  return 0;
}

UINT64 sched_total_ticks(void) { return g_ticks; }

int sched_suspend(UINT64 pid) {
  task_t *t = sched_find_pid(pid);

  if (t == NULL || t->state == TASK_EXITED) {
    return -1;
  }
  if (task_is_vital(t) || t == g_current) {
    return -2;
  }
  if (t->state == TASK_SUSPENDED) {
    return 0;
  }
  t->state = TASK_SUSPENDED;
  SCHED_WHY(WHY_SUSPEND);
  return 0;
}

int sched_resume(UINT64 pid) {
  UINT32 i;

  for (i = 0; i < SCHED_MAX_TASKS; i++) {
    task_t *t = &g_tasks[i];

    if (t->state == TASK_SUSPENDED && t->pid == pid) {
      t->state = TASK_READY;
      t->ready_tick = (UINT32)g_ticks;
      t->woken = 1;
      t->slice = task_slice(t);
      SCHED_WHY(WHY_RESUME);
      return 0;
    }
  }
  return -1;
}

int sched_task_info(UINT32 idx, sched_info_t *out) {
  task_t *t;

  if (out == 0 || idx >= SCHED_MAX_TASKS) {
    return -1;
  }
  t = &g_tasks[idx];
  if (t->state == TASK_FREE) {
    return -1;
  }
  out->pid = t->pid;
  out->state = (UINT8)t->state;
  out->exit_code = t->exit_code;
  out->ticks = t->ticks;
  out->slice = t->slice;
  {
    UINT32 i;

    for (i = 0; i + 1u < sizeof(out->name) && t->name[i] != '\0'; i++) {
      out->name[i] = t->name[i];
    }
    out->name[i] = '\0';
  }
  return 0;
}
