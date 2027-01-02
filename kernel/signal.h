/**
 * Novus OS - signals (acceptance 2.3, item 0051).
 *
 * The kernel had no signal concept at all: a task could only be killed by
 * the kernel, and the only way a program could find out that something had
 * happened was to poll. That made "create / execute / exit / wait / signal"
 * four fifths of a chain.
 *
 * What is here is a small POSIX-shaped signal subsystem:
 *
 *   - A per-task disposition per signal number: the default action, "ignore",
 *     or a user handler address.
 *   - A per-task mask of blocked signals and a per-task pending set.
 *   - kill() and tgkill() to raise a signal at a process or at one thread.
 *   - sigaction(), sigprocmask() and sigpending() to manage the above.
 *
 * Delivery happens on the way back to user mode. When a task is about to
 * run, the scheduler asks the signal layer whether something is pending;
 * if so, the frame it is about to enter is rewritten so that the handler
 * runs first, and the frame the signal interrupted is kept. The handler
 * returns to an address that is deliberately never mapped; the page fault
 * that follows is how the interrupted frame gets back.
 *
 * That last trick is worth spelling out, because it is what keeps the
 * signal path free of a second entry point: the handler's `ret` lands on
 * SIGTRAMP_ADDR, the page-fault handler recognises the address, restores
 * the saved frame and lets the task continue where it was. No trampoline
 * page has to be mapped into every task, and the interrupted syscall
 * (whose instruction pointer was rewound to replay it) replays correctly.
 */

#ifndef NOVUS_SIGNAL_H
#define NOVUS_SIGNAL_H

#include "uefi.h"
#include "idt.h"

/* Signal numbers. The POSIX names are used for the ones that have them. */
#define NSIG 32u

#define SIGHUP  1u
#define SIGINT  2u
#define SIGQUIT 3u
#define SIGILL  4u
#define SIGTRAP 5u
#define SIGABRT 6u
#define SIGBUS  7u
#define SIGFPE  8u
#define SIGKILL 9u
#define SIGUSR1 10u
#define SIGSEGV 11u
#define SIGUSR2 12u
#define SIGPIPE 13u
#define SIGALRM 14u
#define SIGTERM 15u
#define SIGCHLD 17u
#define SIGCONT 18u
#define SIGSTOP 19u
#define SIGWINCH 28u

/* Dispositions. A disposition of zero means "the default action"; one means
 * "ignore". Anything else is a user handler address. */
#define SIG_DFL 0u
#define SIG_IGN 1u

/* sigaction flags. */
#define SA_NOCLDSTOP 0x00000001u
#define SA_NODEFER   0x00000002u
#define SA_ONSTACK   0x00000004u
#define SA_RESTART   0x00000008u

/* sigprocmask "how". */
#define SIG_BLOCK   0u
#define SIG_UNBLOCK 1u
#define SIG_SETMASK 2u

/* The address a signal handler returns to. It is a canonical user address
 * that is deliberately never mapped: the handler's `ret` lands there, the
 * page-fault handler recognises it, and the interrupted frame is restored.
 * It sits below the user half's ceiling and above anything a task maps. */
#define SIGTRAMP_ADDR 0x00007FFFFFFFF000ULL

/* The user-visible sigaction structure. */
typedef struct {
  UINT64 handler;
  UINT64 flags;
  UINT64 mask;
} user_sigaction_t;
_Static_assert(sizeof(user_sigaction_t) == 24u, "sigaction ABI");

/* Last synchronous fault remembered for the current task. A caught
 * SIGSEGV/SIGBUS/... handler can read this through SYS_CRASH op FAULT to
 * learn the faulting address and vector instead of crashing again. */
typedef struct {
  UINT64 valid;
  UINT64 signo;
  UINT64 vector;
  UINT64 errcode;
  UINT64 cr2;
  UINT64 rip;
} signal_fault_t;

/* The per-task signal state. */
typedef struct {
  UINT64      handler[NSIG]; /* disposition per signal number */
  UINT64      flags[NSIG];   /* sigaction flags per signal number */
  UINT64      act_mask[NSIG];/* mask installed while the handler runs */
  UINT64      mask;          /* blocked signals */
  UINT64      pending;       /* raised, not yet delivered */
  UINT64      saved_mask;    /* the mask in force before the handler ran */
  UINT32      delivering;    /* the signal whose handler is running */
  UINT8       in_handler;
  UINT8       saved_valid;   /* `saved` holds an interrupted frame */
  trap_frame_t saved;        /* the frame the signal interrupted */
  signal_fault_t fault;      /* last synchronous fault, for SYS_CRASH */
} signal_state_t;

/* What the scheduler has to do about a pending signal. */
#define SIGNAL_NONE      0 /* nothing to do */
#define SIGNAL_DELIVER   1 /* the frame was rewritten to call the handler */
#define SIGNAL_TERMINATE 2 /* the task must die with this signal */

/* Prepare the subsystem. Called once at boot. */
void signal_init(void);

/* Give a fresh task the default dispositions. */
void signal_reset(signal_state_t *st);

/* Raise a signal.
 *   `pid`  the process (thread group leader) to signal
 *   `tid`  when non-zero, the single thread to signal instead
 * Returns 0 when the signal was accepted, -1 when the target does not
 * exist or the number is not a signal. */
int signal_raise(UINT64 pid, UINT64 tid, UINT32 sig);

/* Install or read a disposition. `old` may be NULL. */
int signal_set_action(signal_state_t *st, UINT32 sig, UINT64 handler,
                      UINT64 flags, UINT64 mask, user_sigaction_t *old);

/* Change the blocked set. `old` may be NULL. */
int signal_set_mask(signal_state_t *st, UINT32 how, UINT64 set, UINT64 *old);

/* The pending set, as sigpending() reports it. */
UINT64 signal_pending_mask(const signal_state_t *st);

/* Is this signal one whose default action is to end the task? */
int signal_default_terminates(UINT32 sig);

/* Deliver a pending signal into the frame that is about to be entered.
 * `cr3` is the caller's page table: the handler's return address has to be
 * written onto the task's own stack.
 * Returns one of SIGNAL_NONE / SIGNAL_DELIVER / SIGNAL_TERMINATE; for
 * SIGNAL_TERMINATE the signal number is written to `sig_out`. */
int signal_deliver(signal_state_t *st, trap_frame_t *f, UINT64 cr3,
                   UINT32 *sig_out);

/* Deliver a synchronous CPU exception as a signal. The faulting task's
 * frame is rewritten to run an installed handler; default/ignored/blocked
 * or nested faults return SIGNAL_TERMINATE instead of retrying forever. */
void signal_note_fault(signal_state_t *st, UINT32 sig, UINT32 vector,
                       UINT64 errcode, UINT64 cr2, int have_cr2, UINT64 rip);
int signal_deliver_fault(signal_state_t *st, trap_frame_t *f, UINT64 cr3,
                         UINT32 sig);

/* Signals whose unhandled death is a program crash and therefore gets a
 * crash record, log and friendly dialog (SIGQUIT/SIGILL/SIGTRAP/SIGABRT/
 * SIGBUS/SIGFPE/SIGSEGV). */
int signal_is_crash_signal(UINT32 sig);

/* Recognise the trampoline address in a page fault. Returns 1 when the
 * fault was the signal trampoline and the interrupted frame has been
 * restored into `f`. */
int signal_trampoline_fault(signal_state_t *st, trap_frame_t *f, UINT64 cr2);

/* How many signals have been raised, delivered and discarded since boot. */
UINT32 signal_raised_count(void);
UINT32 signal_delivered_count(void);
UINT32 signal_discarded_count(void);
UINT32 signal_terminated_count(void);

#endif /* NOVUS_SIGNAL_H */
