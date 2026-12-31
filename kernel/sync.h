/**
 * Novus OS - kernel synchronization primitives (完成度总表 3-6).
 *
 * Before this module the only mutual exclusion in the kernel was the
 * shared_mem CAS spinlock and `cli`/`irq_save` critical sections — which
 * do not cross cores, so any SMP extension was blocked on them (总表
 * 3-6: "多核下关中断不跨核，SMP 扩展前必须补自旋锁").
 *
 * Four primitives, one file, no allocation:
 *   - spinlock_t     plain CAS spin, for lock-free-critical contexts
 *   - irqspin_t      spin + interrupt save/restore, for kernel data
 *   - kmutex_t       owner-tracked mutex; acquire spins with sched_yield()
 *                    (preemptible waiting, not IRQ context)
 *   - ksem_t         counting semaphore over the same guard
 *   - krwlock_t      reader/writer lock: many readers or one writer
 *
 * The blocking primitives wait by spinning with sched_yield(), which is
 * honest about what they are: preemption-friendly busy waits, not parked
 * wait queues. The task doing the waiting stays runnable, so a lock
 * holder on another CPU still gets its slice.
 */

#ifndef SYNC_H
#define SYNC_H

#include "uefi.h"

/* ---- plain spinlock: CAS handoff, no interrupt masking ------------------ */

typedef volatile int spinlock_t;

void spin_init(spinlock_t *l);
void spin_lock(spinlock_t *l);
int  spin_try(spinlock_t *l);
void spin_unlock(spinlock_t *l);
int  spin_held(spinlock_t *l);

/* ---- irqsave spinlock: the kernel-data workhorse ------------------------ */

typedef struct {
    UINT64 flags;   /* saved RFLAGS.IF from the acquiring CPU */
    int    locked;
} irqspin_t;

void irqspin_init(irqspin_t *l);
void irqspin_lock(irqspin_t *l);
int  irqspin_try(irqspin_t *l);
void irqspin_unlock(irqspin_t *l);

/* ---- mutex: owner-tracked, spin-yield wait ------------------------------ */

typedef struct {
    int       locked;
    UINT64    owner;      /* task id of the owner, 0 = none */
    irqspin_t guard;
} kmutex_t;

void mutex_init(kmutex_t *m);
int  mutex_try(kmutex_t *m);
void mutex_acquire(kmutex_t *m);
void mutex_release(kmutex_t *m);
UINT64 mutex_owner(const kmutex_t *m);

/* ---- counting semaphore ------------------------------------------------- */

typedef struct {
    int       count;
    irqspin_t guard;
} ksem_t;

void sem_init(ksem_t *s, int initial);
int  sem_try(ksem_t *s);
void sem_acquire(ksem_t *s);
void sem_release(ksem_t *s);
int  sem_count(const ksem_t *s);

/* ---- reader/writer lock: many readers or one writer --------------------- */

typedef struct {
    int       readers;
    int       writer;
    irqspin_t guard;
} krwlock_t;

void rw_init(krwlock_t *r);
void rd_acquire(krwlock_t *r);
void rd_release(krwlock_t *r);
void wr_acquire(krwlock_t *r);
void wr_release(krwlock_t *r);

/* Deferred-phase semantic selftest. Returns 0 on PASS. */
int sync_selftest(void);

#endif /* SYNC_H */
