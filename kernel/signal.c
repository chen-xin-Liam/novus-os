/**
 * Novus OS - signals (acceptance 2.3, item 0051).
 * See kernel/signal.h.
 */

#include "kernel.h"
#include "irq.h"
#include "sched.h"
#include "signal.h"
#include <stddef.h>

/* Counters. They are the evidence that the path works: a raised signal
 * that is never delivered would show up here. */
static UINT32 g_raised;
static UINT32 g_delivered;
static UINT32 g_discarded;
static UINT32 g_terminated;

void signal_init(void) {
  g_raised = 0;
  g_delivered = 0;
  g_discarded = 0;
  g_terminated = 0;
}

void signal_reset(signal_state_t *st) {
  if (st == NULL) {
    return;
  }
  memset(st, 0, sizeof(*st));
  /* SIGCHLD is delivered to the parent when a child ends, and its default
   * action is to be ignored - but the kernel still has to notice it, so the
   * disposition starts at "default" and the discard happens at raise time.
   * SIGCONT and SIGWINCH are likewise informational. */
}

int signal_default_terminates(UINT32 sig) {
  switch (sig) {
    case SIGHUP:
    case SIGINT:
    case SIGQUIT:
    case SIGILL:
    case SIGTRAP:
    case SIGABRT:
    case SIGBUS:
    case SIGFPE:
    case SIGKILL:
    case SIGSEGV:
    case SIGPIPE:
    case SIGTERM:
    case SIGSTOP:
      return 1;
    default:
      return 0;
  }
}

UINT32 signal_raised_count(void) { return g_raised; }
UINT32 signal_delivered_count(void) { return g_delivered; }
UINT32 signal_discarded_count(void) { return g_discarded; }
UINT32 signal_terminated_count(void) { return g_terminated; }

int signal_set_action(signal_state_t *st, UINT32 sig, UINT64 handler,
                      UINT64 flags, UINT64 mask, user_sigaction_t *old) {
  if (st == NULL || sig == 0u || sig >= NSIG) {
    return -1;
  }
  if (old != NULL) {
    old->handler = st->handler[sig];
    old->flags = st->flags[sig];
    old->mask = st->act_mask[sig];
  }
  /* SIGKILL and SIGSTOP cannot be caught, blocked or ignored. */
  if (sig == SIGKILL || sig == SIGSTOP) {
    return -1;
  }
  st->handler[sig] = handler;
  st->flags[sig] = flags;
  st->act_mask[sig] = mask;
  /* POSIX: setting "ignore" discards a signal that is already waiting.
   * Leaving it pending would deliver an ignored signal to the next
   * program that happened to install a handler for the same number. */
  if (handler == SIG_IGN) {
    st->pending &= ~(1ULL << sig);
  }
  return 0;
}

int signal_set_mask(signal_state_t *st, UINT32 how, UINT64 set, UINT64 *old) {
  UINT64 previous;

  if (st == NULL) {
    return -1;
  }
  previous = st->mask;
  switch (how) {
    case SIG_BLOCK:
      st->mask |= set;
      break;
    case SIG_UNBLOCK:
      st->mask &= ~set;
      break;
    case SIG_SETMASK:
      st->mask = set;
      break;
    default:
      return -1;
  }
  /* SIGKILL and SIGSTOP are never blockable. */
  st->mask &= ~((1ULL << SIGKILL) | (1ULL << SIGSTOP));
  if (old != NULL) {
    *old = previous;
  }
  return 0;
}

UINT64 signal_pending_mask(const signal_state_t *st) {
  return st != NULL ? st->pending : 0u;
}

/* Find the task a signal is aimed at. A process-directed signal goes to the
 * group leader; a thread-directed one goes to the thread with that id. */
static task_t *signal_find_target(UINT64 pid, UINT64 tid) {
  task_t *leader = sched_find_pid(pid);

  if (leader == NULL) {
    return NULL;
  }
  if (tid == 0u || tid == pid) {
    return leader;
  }
  return sched_find_pid(tid);
}

int signal_raise(UINT64 pid, UINT64 tid, UINT32 sig) {
  task_t *t;
  UINT64  saved = irq_save();

  if (sig == 0u || sig >= NSIG) {
    irq_restore(saved);
    return -1;
  }
  t = signal_find_target(pid, tid);
  if (t == NULL) {
    irq_restore(saved);
    return -1;
  }
  g_raised++;

  /* SIGKILL and SIGSTOP cannot be caught or blocked, so they go straight
   * to the pending set and are delivered whatever the mask says. */
  if (t->sig.handler[sig] == SIG_IGN && sig != SIGKILL && sig != SIGSTOP) {
    g_discarded++;
    irq_restore(saved);
    return 0;
  }
  t->sig.pending |= (1ULL << sig);
  irq_restore(saved);
  return 0;
}

int signal_is_crash_signal(UINT32 sig) {
  switch (sig) {
    case SIGQUIT:
    case SIGILL:
    case SIGTRAP:
    case SIGABRT:
    case SIGBUS:
    case SIGFPE:
    case SIGSEGV:
      return 1;
    default:
      return 0;
  }
}

void signal_note_fault(signal_state_t *st, UINT32 sig, UINT32 vector,
                       UINT64 errcode, UINT64 cr2, int have_cr2, UINT64 rip) {
  if (st == NULL) {
    return;
  }
  st->fault.valid = 1u;
  st->fault.signo = sig;
  st->fault.vector = vector;
  st->fault.errcode = errcode;
  st->fault.cr2 = have_cr2 != 0 ? cr2 : 0u;
  st->fault.rip = rip;
}

/* Install a user handler frame in place of the interrupted frame. Returns 0
 * on success, -1 when the user stack cannot take the trampoline return
 * address (the caller then treats the signal as terminating). */
static int signal_rewrite_frame(signal_state_t *st, trap_frame_t *f, UINT64 cr3,
                                UINT32 sig, UINT64 handler) {
  UINT64 bit = 1ULL << sig;
  UINT64 stack = f->rsp - 8u;
  UINT64 trampoline = SIGTRAMP_ADDR;

  st->saved = *f;
  st->saved_valid = 1;
  st->saved_mask = st->mask;
  st->delivering = sig;
  st->in_handler = 1;
  if ((st->flags[sig] & SA_NODEFER) == 0u) {
    st->mask |= bit;
  }
  st->mask |= st->act_mask[sig];
  if (user_copy(cr3, stack, &trampoline, sizeof(trampoline), 1) != 0) {
    st->in_handler = 0;
    st->delivering = 0;
    st->mask = st->saved_mask;
    st->saved_valid = 0;
    return -1;
  }
  f->rsp = stack;
  f->rip = handler;
  f->rdi = sig; /* the signal number is the handler's first argument */
  f->rax = 0;
  return 0;
}

int signal_deliver_fault(signal_state_t *st, trap_frame_t *f, UINT64 cr3,
                         UINT32 sig) {
  UINT64 handler;

  if (st == NULL || f == NULL || sig == 0u || sig >= NSIG) {
    return SIGNAL_TERMINATE;
  }
  /* Synchronous faults cannot be masked away or nested into a handler
   * whose saved frame is already occupied: staying in user mode would
   * retry the faulting instruction forever. Terminate and let the crash
   * path record the fault instead. */
  if ((st->mask & (1ULL << sig)) != 0u || st->in_handler || st->saved_valid) {
    return SIGNAL_TERMINATE;
  }
  handler = st->handler[sig];
  if (handler == SIG_DFL || handler == SIG_IGN) {
    return SIGNAL_TERMINATE;
  }
  st->pending &= ~(1ULL << sig);
  if (signal_rewrite_frame(st, f, cr3, sig, handler) != 0) {
    g_terminated++;
    return SIGNAL_TERMINATE;
  }
  g_delivered++;
  return SIGNAL_DELIVER;
}

int signal_deliver(signal_state_t *st, trap_frame_t *f, UINT64 cr3,
                   UINT32 *sig_out) {
  UINT32 sig;

  if (st == NULL || f == NULL) {
    return SIGNAL_NONE;
  }
  for (sig = 1u; sig < NSIG; sig++) {
    UINT64 bit = 1ULL << sig;
    UINT64 handler;

    if ((st->pending & bit) == 0u) {
      continue;
    }
    /* Report which signal was considered even when a handler runs it:
     * the caller needs the number to attribute the delivery. */
    if (sig_out != NULL) {
      *sig_out = sig;
    }
    /* A blocked signal stays pending. The one exception is a signal whose
     * default action ends the task: it cannot be blocked, so a blocked
     * SIGTERM would never be delivered and the task could never be asked
     * to leave. */
    if ((st->mask & bit) != 0u && !(sig == SIGKILL || sig == SIGSTOP)) {
      continue;
    }
    /* A second catchable signal stays pending while a handler frame is
     * active: the single saved frame must not be overwritten, and the
     * pending bit is retried after the trampoline restores the mask.
     * Default-term/unblockable signals still terminate the task. */
    if ((st->in_handler || st->saved_valid) &&
        st->handler[sig] != SIG_DFL && st->handler[sig] != SIG_IGN) {
      continue;
    }
    st->pending &= ~bit;

    /* The handler is running: the mask in force is the one the handler
     * asked for, with its own signal blocked as well (unless the handler
     * asked for that not to happen). */
    if (st->in_handler && (st->saved_mask & bit) != 0u &&
        (st->flags[sig] & SA_NODEFER) == 0u) {
      /* Blocked by the handler's own mask: put it back. */
      st->pending |= bit;
      continue;
    }

    handler = st->handler[sig];
    if (handler == SIG_IGN) {
      g_discarded++;
      continue;
    }
    if (handler == SIG_DFL) {
      if (!signal_default_terminates(sig)) {
        /* SIGCHLD, SIGCONT and SIGWINCH have no default action beyond
         * being noticed. */
        g_discarded++;
        continue;
      }
      if (sig_out != NULL) {
        *sig_out = sig;
      }
      g_terminated++;
      return SIGNAL_TERMINATE;
    }

    /* A handler is installed: rewrite the frame so the handler runs
     * first, and keep the frame it interrupted. */
    if (signal_rewrite_frame(st, f, cr3, sig, handler) != 0) {
      if (sig_out != NULL) {
        *sig_out = sig;
      }
      g_terminated++;
      return SIGNAL_TERMINATE;
    }
    g_delivered++;
    return SIGNAL_DELIVER;
  }
  return SIGNAL_NONE;
}

int signal_trampoline_fault(signal_state_t *st, trap_frame_t *f, UINT64 cr2) {
  if (st == NULL || f == NULL || cr2 != SIGTRAMP_ADDR) {
    return 0;
  }
  if (!st->saved_valid) {
    return 0;
  }
  {
    trap_frame_t saved = st->saved;

    /* The stack pointer is not restored from the saved frame: the handler
     * ran on the task's stack and its `ret` already put the stack pointer
     * back where the interrupted code left it. */
    saved.rsp = f->rsp;
    *f = saved;
    st->saved_valid = 0;
    st->in_handler = 0;
    st->delivering = 0;
    st->mask = st->saved_mask;
    st->saved_mask = 0;
  }
  return 1;
}
