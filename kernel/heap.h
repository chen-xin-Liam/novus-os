/**
 * Novus OS - page-granular kernel heap (README 3.1 memory partition 4).
 */

#ifndef NOVUS_HEAP_H
#define NOVUS_HEAP_H

#include "uefi.h"

/* Reset the allocation accounting table and print the readiness banner. */
void heap_init(void);

/* Allocate ceil(size / 4 KiB) zeroed pages in a shared 256 MiB virtual
 * window. Physical pages need not be adjacent. DMA users must use the PMM
 * explicitly. Returns NULL on physical/virtual exhaustion or a full table.
 *
 * The call owns the block until it passes the pointer to kfree() or
 * kfree_ptr(). The returned pointer is page aligned and its contents are
 * zeroed. */
void *kmalloc(UINT64 size);

/* Release a block obtained from kmalloc(), page by page. A pointer that
 * the heap never handed out, or one that was already released, is reported
 * as an error and leaves the heap unchanged. */
void kfree(void *ptr);

/* Release a block and clear the caller's pointer. This is the form to use
 * whenever the pointer stays reachable afterwards: a freed block that is
 * still in a variable is a use-after-free waiting to happen. */
void kfree_ptr(void **pp);

/* The number of pages behind a block, or 0 for a pointer the heap does not
 * own. Useful for accounting and for tests that need the exact size. */
UINT32 kalloc_pages(const void *ptr);

/* How often the heap saw a double free, and how often it was asked to
 * release a foreign pointer. Both are caller bugs; the counters are read
 * by the self test and the health line. */
UINT32 heap_double_free_count(void);
UINT32 heap_foreign_free_count(void);

/* Allocate a 3-page block, write and verify a byte pattern across it,
 * free it and check the PMM free count is restored; prints PASS/FAIL. */
void heap_selftest(void);

#endif /* NOVUS_HEAP_H */
