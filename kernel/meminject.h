/**
 * Novus OS - fault injection for the memory allocator.
 *
 * The hooks are compiled out unless CONFIG_NOVUS_MEM_INJECT is enabled, so
 * a production image pays nothing for them. Tests use them to prove that
 * an allocation failure returns NULL (and never panics) and that metadata
 * corruption is detected by the heap guards instead of being trusted.
 */

#ifndef NOVUS_MEMINJECT_H
#define NOVUS_MEMINJECT_H

#include "uefi.h"

#if CONFIG_NOVUS_MEM_INJECT

/* Clear the counter and the scheduled failure. */
void mem_inject_reset(void);

/* Fail the Nth subsequent kmalloc() call; 0 disables. */
void mem_inject_fail_alloc_at(UINT64 nth);

/* Called by kmalloc(); returns 1 when this allocation must fail. */
int mem_inject_consume_alloc(void);

/* Number of kmalloc calls seen since the last reset. */
UINT64 mem_inject_alloc_calls(void);

/* XOR one byte at `addr`, simulating a single-byte memory disturbance. */
void mem_inject_flip(void *addr);

#else /* CONFIG_NOVUS_MEM_INJECT */

static inline void mem_inject_reset(void) {}
static inline void mem_inject_fail_alloc_at(UINT64 nth) { (void)nth; }
static inline int mem_inject_consume_alloc(void) { return 0; }
static inline UINT64 mem_inject_alloc_calls(void) { return 0u; }
static inline void mem_inject_flip(void *addr) { (void)addr; }

#endif /* CONFIG_NOVUS_MEM_INJECT */

#endif /* NOVUS_MEMINJECT_H */
