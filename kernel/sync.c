/**
 * Novus OS - kernel synchronization primitives. See kernel/sync.h.
 */

#include "kernel.h"
#include "irq.h"
#include "sched.h"
#include "sync.h"
#include "klog.h"

/* ---- plain spinlock ------------------------------------------------------ */

void spin_init(spinlock_t *l) {
  *l = 0;
}

void spin_lock(spinlock_t *l) {
  while (__sync_lock_test_and_set(l, 1) != 0) {
    /* The holder is either on another CPU or pre-empted; pausing the
     * pipeline between attempts keeps the bus quieter under contention. */
    __asm__ volatile("pause");
  }
}

int spin_try(spinlock_t *l) {
  return __sync_lock_test_and_set(l, 1) == 0;
}

void spin_unlock(spinlock_t *l) {
  __sync_lock_release(l);
}

int spin_held(spinlock_t *l) {
  return *l != 0;
}

/* ---- irqsave spinlock ---------------------------------------------------- */

void irqspin_init(irqspin_t *l) {
  l->flags = 0;
  l->locked = 0;
}

void irqspin_lock(irqspin_t *l) {
  UINT64 flags = irq_save();

  while (__sync_lock_test_and_set(&l->locked, 1) != 0) {
    irq_restore(flags);
    __asm__ volatile("pause");
    flags = irq_save();
  }
  l->flags = flags;
}

int irqspin_try(irqspin_t *l) {
  UINT64 flags = irq_save();

  if (__sync_lock_test_and_set(&l->locked, 1) != 0) {
    irq_restore(flags);
    return 0;
  }
  l->flags = flags;
  return 1;
}

void irqspin_unlock(irqspin_t *l) {
  UINT64 flags = l->flags;

  __sync_lock_release(&l->locked);
  irq_restore(flags);
}

/* ---- mutex ---------------------------------------------------------------- */

void mutex_init(kmutex_t *m) {
  m->locked = 0;
  m->owner = 0;
  irqspin_init(&m->guard);
}

int mutex_try(kmutex_t *m) {
  int got = 0;

  irqspin_lock(&m->guard);
  if (!m->locked) {
    m->locked = 1;
    task_t *t = sched_current();
    m->owner = t != NULL ? t->pid : 1u; /* 1 = kernel on behalf of no task */
    got = 1;
  }
  irqspin_unlock(&m->guard);
  return got;
}

void mutex_acquire(kmutex_t *m) {
  for (;;) {
    if (mutex_try(m)) {
      return;
    }
    sched_yield();
  }
}

void mutex_release(kmutex_t *m) {
  irqspin_lock(&m->guard);
  m->owner = 0;
  m->locked = 0;
  irqspin_unlock(&m->guard);
}

UINT64 mutex_owner(const kmutex_t *m) {
  return m->owner;
}

/* ---- counting semaphore --------------------------------------------------- */

void sem_init(ksem_t *s, int initial) {
  s->count = initial;
  irqspin_init(&s->guard);
}

int sem_try(ksem_t *s) {
  int got = 0;

  irqspin_lock(&s->guard);
  if (s->count > 0) {
    s->count--;
    got = 1;
  }
  irqspin_unlock(&s->guard);
  return got;
}

void sem_acquire(ksem_t *s) {
  while (!sem_try(s)) {
    sched_yield();
  }
}

void sem_release(ksem_t *s) {
  irqspin_lock(&s->guard);
  s->count++;
  irqspin_unlock(&s->guard);
}

int sem_count(const ksem_t *s) {
  return s->count;
}

/* ---- reader/writer lock --------------------------------------------------- */

void rw_init(krwlock_t *r) {
  r->readers = 0;
  r->writer = 0;
  irqspin_init(&r->guard);
}

void rd_acquire(krwlock_t *r) {
  for (;;) {
    int got = 0;

    irqspin_lock(&r->guard);
    if (!r->writer) {
      r->readers++;
      got = 1;
    }
    irqspin_unlock(&r->guard);
    if (got) {
      return;
    }
    sched_yield();
  }
}

void rd_release(krwlock_t *r) {
  irqspin_lock(&r->guard);
  if (r->readers > 0) {
    r->readers--;
  }
  irqspin_unlock(&r->guard);
}

void wr_acquire(krwlock_t *r) {
  for (;;) {
    int got = 0;

    irqspin_lock(&r->guard);
    if (!r->writer && r->readers == 0) {
      r->writer = 1;
      got = 1;
    }
    irqspin_unlock(&r->guard);
    if (got) {
      return;
    }
    sched_yield();
  }
}

void wr_release(krwlock_t *r) {
  irqspin_lock(&r->guard);
  r->writer = 0;
  irqspin_unlock(&r->guard);
}

/* ---- selftest -------------------------------------------------------------- */

static int sync_fail;

/* The deferred phase runs after the console is bound to the framebuffer,
 * so plain kputs() would paint the evidence onto the glass where nobody
 * collects it; the serial log only carries klog_emit() lines. */
static void sync_emit(char lead, const char *msg) {
  char buf[96];
  UINTN n = 0;

  buf[n++] = '['; buf[n++] = 'S'; buf[n++] = 'Y'; buf[n++] = 'N'; buf[n++] = 'C';
  buf[n++] = ']'; buf[n++] = ' '; buf[n++] = lead; buf[n++] = ' ';
  while (*msg != '\0' && n < sizeof(buf) - 1u) {
    buf[n++] = *msg++;
  }
  buf[n] = '\0';
  klog_emit(KLOG_INFO, buf);
}

static void sync_check(const char *name, int cond) {
  if (!cond) {
    sync_fail = 1;
  }
  sync_emit(cond ? 'o' : 'F', name);
}

int sync_selftest(void) {
  spinlock_t sl;
  irqspin_t il;
  kmutex_t mu;
  ksem_t sem;
  krwlock_t rw;

  sync_fail = 0;

  /* Plain spinlock: free -> held -> free, and try fails while held. */
  spin_init(&sl);
  spin_lock(&sl);
  sync_check("spin held", spin_held(&sl));
  sync_check("spin try rejects held", spin_try(&sl) == 0);
  spin_unlock(&sl);
  sync_check("spin try takes free", spin_try(&sl) == 1);
  spin_unlock(&sl);
  sync_check("spin free again", !spin_held(&sl));

  /* irqsave spinlock: flags round-trip, nesting depth 1. */
  irqspin_init(&il);
  irqspin_lock(&il);
  sync_check("irqspin locked", il.locked == 1);
  sync_check("irqspin try rejects held", irqspin_try(&il) == 0);
  irqspin_unlock(&il);
  sync_check("irqspin unlocked", il.locked == 0);

  /* Mutex: ownership recorded, re-try by the owner is refused, release
   * clears both fields, and a fresh acquire works after release. */
  mutex_init(&mu);
  sync_check("mutex try acquires", mutex_try(&mu) == 1);
  {
    task_t *t = sched_current();

    if (t != NULL) {
      sync_check("mutex owner recorded", mutex_owner(&mu) == t->pid);
    } else {
      sync_check("mutex owner recorded (no task)", mutex_owner(&mu) != 0);
    }
  }
  sync_check("mutex try rejects relock", mutex_try(&mu) == 0);
  mutex_release(&mu);
  sync_check("mutex owner cleared", mutex_owner(&mu) == 0);
  sync_check("mutex re-acquire", mutex_try(&mu) == 1);
  mutex_release(&mu);

  /* Semaphore: counting honouring, exhaustion, release restores. */
  sem_init(&sem, 2);
  sync_check("sem first take", sem_try(&sem) == 1);
  sync_check("sem second take", sem_try(&sem) == 1);
  sync_check("sem exhausted", sem_try(&sem) == 0);
  sem_release(&sem);
  sync_check("sem release restores", sem_count(&sem) == 1);
  sync_check("sem take after release", sem_try(&sem) == 1);

  /* RW lock: many readers pass, writer excluded by readers, reader
   * excluded by writer, and everything clears. */
  rw_init(&rw);
  rd_acquire(&rw);
  rd_acquire(&rw);
  sync_check("rw two readers", rw.readers == 2 && rw.writer == 0);
  {
    /* wr_acquire would spin forever with a reader active; verify the
     * exclusion predicate instead of blocking. */
    int wr_would_block;
    irqspin_lock(&rw.guard);
    wr_would_block = rw.writer || rw.readers > 0;
    irqspin_unlock(&rw.guard);
    sync_check("rw writer excluded by readers", wr_would_block);
  }
  rd_release(&rw);
  rd_release(&rw);
  wr_acquire(&rw);
  sync_check("rw writer holds", rw.writer == 1 && rw.readers == 0);
  {
    int rd_would_block;
    irqspin_lock(&rw.guard);
    rd_would_block = rw.writer != 0;
    irqspin_unlock(&rw.guard);
    sync_check("rw reader excluded by writer", rd_would_block);
  }
  wr_release(&rw);
  sync_check("rw cleared", rw.writer == 0 && rw.readers == 0);

  if (sync_fail) {
    klog_emit(KLOG_ERR, "[SYNC] selftest FAIL");
    return 1;
  }
  klog_emit(KLOG_INFO, "[SYNC] selftest PASS: spin/irqspin/mutex/sem/rwlock");
  return 0;
}
