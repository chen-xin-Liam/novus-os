/**
 * Novus OS - tasks and the scheduler (M4).
 *
 * One task per NUC process. Each has its own page table (CR3), its own
 * ring-0 stack, and a saved trap frame. Switching tasks is not a separate
 * assembly routine: trap_dispatch() returns the frame to resume, and the
 * trap stub iretq's into it. That is why there is a task_t::rsp and no
 * task_t::context - the full register state lives in the frame on the
 * task's kernel stack.
 *
 * Every task runs in ring 3. A kernel thread would need a second kind of
 * frame (ring0->ring0 iret pops three words, not five); making the idle
 * task a user program that loops on the yield syscall keeps one frame
 * shape for all of them and one return path.
 *
 * Preemption: the LAPIC timer fires at IDT_TIMER_VECTOR, sched_tick()
 * counts down the slice, and once it expires the timer's own return path
 * switches to the next task. An interrupt arriving while the kernel is
 * already running is counted but never switches - interrupt gates clear
 * IF on entry, so the kernel never runs with a half-saved context.
 */

#ifndef NOVUS_SCHED_H
#define NOVUS_SCHED_H

#include "uefi.h"
#include "idt.h"
#include "vm.h"
#include "signal.h"
#include "tune.h"

/* The number of task slots. Each slot costs a 64 KiB ring-0 stack out of
 * the kernel's BSS, so the number is a memory decision as much as a
 * scheduling one. Sixteen leaves room for the boot tasks (idle, init, the
 * NX probe), a handful of applications and the thread groups they start,
 * while still being a hard ceiling: a request past it is refused with an
 * error, never a crash. */
#define SCHED_MAX_TASKS   16
#define SCHED_KSTACK_PAGES 16u /* 64 KiB ring-0 stack per task */
#define SCHED_SLICE_TICKS 4u   /* timer ticks per time slice */
#define SCHED_FOREGROUND_NONE (~0ULL)
#define TASK_FD_MAX 16u

/* The longest a dead child may sit in the task table waiting for a parent
 * that never asks for its status. Two seconds at 100 Hz: long enough for a
 * parent that is busy to come round for it, short enough that a parent
 * which died or does not care cannot fill the table. */
#define SCHED_ZOMBIE_GRACE_TICKS 200u

/* A descriptor remembers which mounted back end owns its inode. Without
 * this, reading a file under /media/usb0 would use the root back end. */
struct vfs_fs;

#define TASK_FREE    0
#define TASK_READY   1
#define TASK_RUNNING 2
#define TASK_EXITED  3
#define TASK_BLOCKED 4 /* parked on an IPC port (M6) */
#define TASK_SUSPENDED 5 /* stopped by the task manager (M10) */

/* Which user ABI the task was started under. NUC images get the full
 * syscall table; Win32 images are held to SYS_WIN32 and SYS_EXIT by the
 * dispatcher, which is the prototype's stand-in for a separate CAP group.
 * WOW32 is a PE32 image running in the long mode compatibility submode:
 * 32-bit CS, 32-bit stack, and int 0x80 instead of the 64-bit syscall gate. */
#define TASK_ABI_NUC   0
#define TASK_ABI_WIN32 1
#define TASK_ABI_WOW32 2

typedef struct task {
  int      id;
  UINT64   pid;   /* equals id, but 64-bit like ipc_hdr_t::sender */
  UINT64   ppid;  /* creator PID, or zero for boot tasks */
  /* Thread group. A process and the threads it started share one address
   * space and one identity; `tid` is this task's own id and `tgid` the
   * group leader's. A task that is not a thread has tid == pid and
   * tgid == ppid-independent group of its own. */
  UINT64   tid;
  UINT64   tgid;
  UINT32   group_threads; /* live threads in the group (leader only) */
  UINT8    is_thread;     /* this task is a thread of another task */
  UINT8    owns_space;    /* this task frees the shared address space */
  UINT8    owns_uid;      /* this task owns the identity and its budget */
  int      state;
  char     name[16];
  UINT64   kstack_top; /* top of the ring-0 stack: TSS.RSP0 and the
                        * syscall entry stack */
  UINT64   kstack_phys; /* base of that stack's contiguous run, so the
                         * pages can be returned when the task is reaped */
  UINT64   rsp;        /* saved trap frame inside that stack */
  UINT64   cr3;
  vm_space_t space;    /* owned by the task; a copy of the loader's space,
                        * freed only after the task has been switched away */
  UINT32   ticks;
  UINT32   slice;
  /* Low-level tuning state (TUNE_ID_*). sched_prio defaults to NORMAL;
   * slice_req 0 means task_slice() calculates the budget from the class,
   * foreground state and the global mode. dispatches counts how many times
   * the task was handed the CPU, for tuning feedback. */
  UINT8    sched_prio;
  UINT8    tune_pad[3];
  UINT32   slice_req;
  UINT32   dispatches;
  /* Tick at which the task last became READY, and whether it became READY
   * because something woke it (an IPC message landed, a sleep expired, a
   * child exited) rather than because its slice ran out. A woken task is
   * dispatched on the very next switch: it was waiting for exactly the event
   * that just arrived, and putting it behind every runnable task is what made
   * a typed character take a second to appear (see task_pick_next). */
  UINT32   ready_tick;
  UINT8    woken;
  UINT8    foreground;
  UINT8    tick_worker;   /* set only by the kernel worker loader */
  UINT8    expect_fault;  /* this task was loaded to fault on purpose (the
                           * NX probe): its #PF is a measurement, not a crash,
                           * so the trap handler reports it at info level and
                           * lets it exit 0 instead of as a terminated task */
  UINT8    wait_timed;    /* zero is also a valid wrapped deadline */
  UINT32   started; /* tick when the task was created */
  int      exit_code;
  /* Per-task I/O accounting for the task manager. Byte totals accumulate in
   * the scheduler; the sysinfo record exposes them in KB. Network RX/TX is
   * attributed best-effort to the task driving the protocol stack. */
  UINT64   disk_bytes;
  UINT64   net_rx_bytes;
  UINT64   net_tx_bytes;
  UINT64   wait_child;    /* child PID for a blocked wait, zero otherwise */
  UINT8    waitable;      /* forked child whose parent owns its exit status */
  UINT8    wait_any;      /* the blocked wait takes any child, not one PID */
  UINT8    wait_want_pid; /* the woken waiter wants the child's pid, not
                            * its exit status */
  UINT64   wait_status_ptr; /* where the exit status is written on wake */
  UINT32   wait_exit_code;  /* the status the woken waiter collects */
  UINT64   zombie_since;  /* tick at which an uncollected child exited */
  UINT8    fx_state[512] __attribute__((aligned(16)));
  UINT64   wait_port;     /* IPC port a blocked task is parked on */
  UINT64   wait_deadline; /* tick at which a timed park expires */
  int      wait_err;      /* error to hand back when the task resumes */
  UINT8    abi;           /* TASK_ABI_*: what the task is allowed to call */
  UINT32   uid;           /* identity from the UID table; 0 = the kernel */
  UINT32   sandbox_flags; /* SANDBOX_DENY_* bits; only ever added by the task */
  UINT32   win32_last_error; /* Win32 GetLastError state */
  UINT32   wow_tls[64];      /* WOW32 TlsAlloc slots (index 0 = allocated) */
  UINT64   win32_image_base; /* PE image base, for GetModuleHandleA */
  UINT64   teb_va;   /* Win32 TEB in the task's own space, installed as
                      * MSR_FS_BASE on every switch. Zero for a NUC task:
                      * those have no TEB and never touch %fs. */
  struct {
    UINT32 ino;
    UINT32 dir_index;
    UINT64 offset;
    struct vfs_fs *fs;
    UINT8  used;
    UINT8  is_dir;
    UINT8  access; /* zero is the legacy read/write contract */
    UINT8  description; /* native shared state index; zero for Win32 */
    UINT8  pad[4];
  } fd[TASK_FD_MAX];
  struct {
    UINT64 offset;
    UINT32 dir_index;
    UINT16 status;
    UINT16 refs;
  } fd_state[TASK_FD_MAX];
  /* A thread does not keep its own descriptor table: it points at the table
   * of the task that owns the group's descriptors (NULL means this task owns
   * its own). POSIX says descriptors belong to the process, so a file one
   * thread opens has to be readable in another, and close() in one thread has
   * to be seen by the rest. The kernel used to copy the table at thread
   * creation instead, which made every thread a separate descriptor namespace
   * that drifted away from the other threads of the same program. See
   * task_fd_table() in sched.c for how the table survives an owner's exit. */
  struct task *fd_owner;
  /* Signals: the dispositions, the blocked set and the pending set, plus
   * the frame a delivered signal interrupted. */
  signal_state_t sig;
  struct task *next;
} task_t;

/* GDT, TSS, IDT, the timer and the idle task. Interrupts stay off. */
void sched_init(UINT64 mmap, UINT64 size, UINT64 stride);

/* Build a ready task for a ring-3 entry point. The space is copied into
 * the task, which then owns it: on success the caller must not free it.
 * Returns the task, or NULL. The task's CR3 is installed on the first
 * switch to it. */
task_t *sched_create_user(const char *name, const vm_space_t *space,
                          UINT64 entry, UINT64 user_rsp);

/* Same, but records the user ABI the task runs under (TASK_ABI_*). The
 * Win32 loader uses this so the syscall dispatcher can hold the process to
 * its own call set; sched_create_user() is the NUC wrapper. */
task_t *sched_create_user_ex(const char *name, const vm_space_t *space,
                             UINT64 entry, UINT64 user_rsp, UINT8 abi,
                             UINT32 uid);

/* Creator to record for the next task sched_create_user_ex() builds.
 *
 * A launch serviced from the timer tick (the sysinfo spawn requests are
 * answered there) runs with g_current set to whichever task the interrupt
 * landed on, so the child used to inherit that bystander - often the idle
 * task, PID 0 - as its parent. The result was a process list where every
 * spawned application looked like a boot task and the task tree never
 * nested. The service sets this to the IPC sender before it launches and
 * clears it afterwards; the value is one-shot and ignored if the task has
 * already gone away. */
void sched_set_launch_parent(UINT64 pid);

/* Load the first task and drop into ring 3. Never returns. */
void sched_start(void) __attribute__((noreturn));

/* Called from trap_dispatch() with the frame the trap arrived on; returns
 * the frame to resume (the same one, or another task's). */
UINT64 sched_switch_frame(UINT64 current_frame);

/* BSP task context only: keep device IRQs enabled while excluding task
 * switches during non-reentrant kernel I/O. Do not block or yield here. */
void sched_preempt_disable(void);
void sched_preempt_enable(void);
void sched_log_checkpoint(int force);

/* Timer tick: charge the slice, ask for a switch when it runs out. */
void sched_tick(void);

/* Worst wake-to-run delay in ticks since the last call, and reset. A task
 * that is woken (by an IPC message or by an expired sleep) should be running
 * on the next switch; anything larger than a couple of ticks is a stuck
 * input path, not a busy machine. The WM prints it with its own counters. */
UINT32 sched_wake_latency_take(void);

/* Kernel WM only, with interrupts disabled; NONE selects the kernel shell. */
int sched_set_foreground(UINT64 pid);
int sched_selftest(void);

/* Low-level tuning (kernel/tune.h). All functions return 0 on success or a
 * negative errno; sched_tune_info() returns 0 and fills the snapshot. */
int sched_tune_apply(UINT64 pid, UINT32 id, UINT32 value);
int sched_tune_info(UINT64 pid, UINT32 *prio, UINT32 *slice_cfg,
                    UINT32 *slice_eff, UINT32 *dispatches, UINT32 *ticks);
UINT32 sched_perf_mode(void);
UINT32 sched_base_slice(void);
int sched_perf_set_mode(UINT32 mode);

/* Mark the running task as finished. The switch happens on the way out of
 * the trap. */
void sched_exit_current(int code);
INT64 sched_fork(const trap_frame_t *frame);
INT64 sched_wait(UINT64 pid);

/* waitpid(pid, options, status).
 *
 *   pid      the child to wait for, or -1 for any child
 *   options  1 = WNOHANG: do not block, answer 0 when nothing has exited
 *   status   where the exit status is written, or NULL
 *
 * Returns the pid of the collected child, 0 when WNOHANG found nothing
 * ready, or -ECHILD when the caller has no child at all. */
#define SCHED_WNOHANG 1u
INT64 sched_waitpid(INT64 pid, UINT32 options, UINT64 status_ptr);

/* Start a thread inside the caller's address space.
 *
 *   entry   the user address the thread begins at
 *   arg     the value handed to the thread in RDI
 *   stack   the user stack for the thread, or 0 to let the kernel map one
 *
 * Returns the new thread's id, or a negative error. The thread shares the
 * caller's pages, so the caller must not free them while it runs. */
INT64 sched_clone_thread(const trap_frame_t *frame, UINT64 entry, UINT64 arg,
                         UINT64 stack);

/* Replace the running task's image with a new one, keeping its pid, its
 * identity and its open descriptors. `frame` is the trap frame the call
 * arrived on; its entry point and stack are replaced with the new
 * image's. Returns 0 on success or a negative SVC_E* code. */
int sched_exec_current(trap_frame_t *frame, const char *path);

/* The kernel's init task: the parent every orphan is reparented to. Its
 * pid, or 0 when there is no init task. */
UINT64 sched_init_pid(void);

/* Counters, for the acceptance evidence and the task manager. */
UINT32 sched_live_count(void);
UINT32 sched_zombie_count(void);
UINT32 sched_orphan_count(void);
UINT32 sched_thread_count(void);
UINT32 sched_zombies_reaped(void);
UINT32 sched_orphans_reparented(void);
UINT32 sched_reap_failures(void);

/* The number of task slots that exist, and the number in use. */
UINT32 sched_task_capacity(void);
UINT32 sched_task_used(void);

/* End a task by pid, from outside (the settings panel's "end task").
 * 0 = terminated, -1 = no such task, -2 = refused (idle/spin),
 * -3 = it was already exiting. Reaped by the next scheduler sweep. */
int sched_kill(UINT64 pid);

/* Give up the rest of the slice (SYS_YIELD). */
void sched_yield(void);

/* 1 when the calling task is "idle" and no other task is READY: a yield then
 * has nowhere to go, so the caller parks until the next tick instead of
 * bouncing back into ring 3 at full speed (B-34). */
int sched_yield_is_idle_only(void);

/* Park the running task on `port` until a message arrives (or the timeout
 * expires). The switch happens on the way out of the trap, so the caller
 * must also rewind the frame it wants re-executed. */
void sched_park(UINT64 port, UINT32 timeout_ticks);

/* Make every task parked on `port` runnable again. */
void sched_wake_port(UINT64 port);

/* Bounded timeline of one task across park/wake/dispatch/preempt, used by the
 * WM's keystroke ladder: it says whether the missing second is spent waiting
 * for the scheduler or spent inside the client. */
void sched_watch(UINT64 pid);

/* Timer tick count, used for park deadlines. */
UINT64 sched_ticks(void);
/* Coalesced intervals recovered from the monotonic clock. */
UINT64 sched_lost_ticks(void);

task_t *sched_current(void);
/* Called with task switching serialized by the filesystem syscall path.
 * An inode of zero checks the entire volume, including directory handles. */
int sched_fs_busy(const struct vfs_fs *fs, UINT32 ino);

/* The task whose fd[]/fd_state[] this task's descriptors actually live in.
 * Returns `t` for a task that owns its table, and the owner for a thread; the
 * syscall and Win32 layers must go through this, or a thread would read a
 * table nobody else can see. NULL only for a NULL argument. */
task_t *task_fd_table(task_t *t);

/* Read as "the table this task's descriptors live in". Every fd[]/fd_state[]
 * access in the syscall and Win32 layers goes through this, so a thread sees
 * the program's descriptors rather than a private copy of them. */
#define TASK_FD(t) task_fd_table(t)

/* Give the descriptor table of `t` to one of its threads. Called when the
 * owner exits or is reaped while threads are still alive: the table is copied
 * into the heir, which becomes the owner, and the remaining threads are
 * repointed at it. A no-op when `t` is not an owner or no thread is left -
 * the caller clears the table afterwards either way. */
void sched_fd_handoff(task_t *t);

/* Task by pid, or NULL. */
task_t *sched_find_pid(UINT64 pid);

/* Task by name among live tasks, or NULL. */
task_t *sched_find_name(const char *name);

/* Snapshot of one task slot, for the task manager. Returns 0 on
 * success, -1 for a free or out-of-range slot. The record is 40 bytes so
 * three records plus the list header still fit one 128-byte IPC payload.
 * PID/PPID are 32-bit: scheduler slots are in the SCHED_MAX_TASKS range. */
typedef struct {
  UINT32 pid;
  UINT32 ppid;
  UINT32 cpu_ticks;
  UINT32 mem_pages;
  UINT32 disk_kb;
  UINT32 net_rx_kb;
  UINT32 net_tx_kb;
  UINT8  state;
  UINT8  prio;
  char   name[10];
} sched_info2_t;

typedef struct {
  UINT64 pid;
  UINT32 ticks;
  INT32  exit_code;
  UINT8  state;
  UINT8  slice;
  char   name[16];
  UINT8  pad[2];
} sched_info_t;

typedef struct {
  UINT64 pid;
  UINT64 ppid;
  UINT64 state;
  char name[16];
} sched_process_info_t;

UINT32 sched_process_list(sched_process_info_t *out, UINT32 cap);
UINT32 sched_task_count(void);
int    sched_task_info(UINT32 idx, sched_info_t *out);
int    sched_task_info2(UINT32 idx, sched_info2_t *out);
UINT64 sched_total_ticks(void);

/* Cumulative scheduler tick counters for the task manager's live CPU
 * monitor. `core_busy` receives up to `max_cores` per-core busy ticks
 * (only core 0 schedules work on the current BSP-only scheduler; the
 * remaining slots stay zero). */
void sched_monitor_cpu(UINT64 *total_ticks, UINT64 *busy_ticks,
                       UINT64 *core_busy, UINT32 max_cores);

/* Suspend/resume for the task manager. 0 = done, -1 = no such task,
 * -2 = refused (idle/spin/current). */
int    sched_suspend(UINT64 pid);
int    sched_resume(UINT64 pid);

/* Count of tasks that have exited, for the boot log. */
UINT32 sched_exit_count(void);

#endif /* NOVUS_SCHED_H */
