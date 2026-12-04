/**
 * Novus OS - page-granular kernel heap (README 3.1 memory partition 4).
 *
 * kmalloc() rounds requests to whole 4 KiB pages and maps individual PMM
 * pages into a contiguous virtual window; kfree() unmaps them. Every
 * allocation consumes a whole number of pages.
 *
 * Accounting: kfree() must know how many pages belong to a pointer. The
 * count is stored in a fixed-size allocation record table (linear search)
 * instead of a header in front of the user data - the caller would
 * overwrite a page header immediately. When the table is full kmalloc()
 * fails with a console warning; 256 concurrent allocations are plenty
 * for M1.
 */

#include "kernel.h"
#include "heap.h"
#include "irq.h"
#include "mm.h"
#include "pmm.h"

#define HEAP_MAX_ALLOCS 256
/* Per-record tag. A wild write into the table would otherwise make
 * kfree() unmap pages that belong to somebody else; the tag turns that
 * into a reported error instead of a corrupted address space. */
#define HEAP_MAGIC 0x4B4D414C4C4F4331ULL /* "KMALLOC1" */
/* Recently released blocks. A free of one of these is a double free, which
 * is a different bug from "this pointer never came from the heap". */
#define HEAP_TOMB_MAX 16

typedef struct {
  UINT64 magic;
  void  *ptr;   /* first virtual page of the block */
  UINT64 pages; /* number of pages in the block */
} heap_rec_t;

static heap_rec_t g_heap_recs[HEAP_MAX_ALLOCS];
static void       *g_heap_tomb[HEAP_TOMB_MAX];
static UINT32      g_heap_tomb_n;
static UINT32      g_heap_double_free;
static UINT32      g_heap_foreign_free;
/* The self test releases the same block twice on purpose; the report is
 * suppressed there so a healthy boot log stays free of error lines. */
static int         g_heap_quiet;

/* Mutual exclusion for the table and the first-fit search.
 *
 * Interrupts stay off for the whole critical section, so a timer interrupt
 * can never interrupt a half-updated table - the shell loads an icon from
 * the timer tick while a task allocates a buffer, and both walk the same
 * records. The spin lock covers the second CPU as well; its holder is a
 * task there, not an interrupt, so waiting for it always ends. */
static volatile int g_heap_lock;

static void heap_lock(UINT64 *flags) {
  *flags = irq_save();
  while (__sync_lock_test_and_set(&g_heap_lock, 1) != 0) {
    /* wait for the other CPU */
  }
}

static void heap_unlock(UINT64 flags) {
  __sync_lock_release(&g_heap_lock);
  irq_restore(flags);
}

void heap_init(void) {
  memset(g_heap_recs, 0, sizeof(g_heap_recs));
  memset(g_heap_tomb, 0, sizeof(g_heap_tomb));
  g_heap_tomb_n = 0u;
  g_heap_double_free = 0u;
  g_heap_foreign_free = 0u;
  kputs("[HEAP] virtually contiguous page heap ready (256 MiB window)\n");
}

void *kmalloc(UINT64 size) {
  UINT64 pages, i, offset = 0, flags;
  void *first;
  heap_rec_t *rec = 0;

  if (size == 0) {
    return 0;
  }
  if (size > MM_HEAP_SIZE) {
    kputs("[HEAP] warning: allocation size too large\n");
    return 0;
  }
  pages = (size + MM_PAGE_SIZE - 1) / MM_PAGE_SIZE; /* round up to pages */

  heap_lock(&flags);
  for (i = 0; i < HEAP_MAX_ALLOCS; i++) {
    if (g_heap_recs[i].magic != HEAP_MAGIC) {
      rec = &g_heap_recs[i];
      break;
    }
  }
  if (rec == 0) {
    heap_unlock(flags);
    kputs("[HEAP] warning: allocation table full, kmalloc failed\n");
    return 0;
  }

  /* First fit over live virtual ranges. Restart after each collision;
   * freed ranges are reusable, including after allocation failure. */
  for (i = 0; i < HEAP_MAX_ALLOCS; i++) {
    heap_rec_t *other = &g_heap_recs[i];
    UINT64 start;
    if (other->magic != HEAP_MAGIC) continue;
    start = (UINT64)(UINTN)other->ptr - MM_HEAP_BASE;
    if (offset < start + other->pages * MM_PAGE_SIZE &&
        start < offset + pages * MM_PAGE_SIZE) {
      offset = start + other->pages * MM_PAGE_SIZE;
      i = (UINT64)-1;
    }
  }
  if (offset > MM_HEAP_SIZE - pages * MM_PAGE_SIZE ||
      mm_heap_map(offset, (UINT32)pages) != 0) {
    heap_unlock(flags);
    kputs("[HEAP] warning: out of memory, kmalloc failed\n");
    return 0;
  }
  first = (void *)(UINTN)(MM_HEAP_BASE + offset);
  memset(first, 0, pages * MM_PAGE_SIZE);

  rec->magic = HEAP_MAGIC;
  rec->ptr = first;
  rec->pages = pages;
  heap_unlock(flags);
  return first;
}

void kfree(void *ptr) {
  UINT64 i, flags;
  heap_rec_t *rec = 0;
  int tomb = 0;

  if (ptr == 0) {
    return;
  }
  heap_lock(&flags);
  for (i = 0; i < HEAP_MAX_ALLOCS; i++) {
    if (g_heap_recs[i].magic == HEAP_MAGIC && g_heap_recs[i].ptr == ptr) {
      rec = &g_heap_recs[i];
      break;
    }
  }
  if (rec == 0) {
    /* Is this a block that was already released? */
    for (i = 0; i < g_heap_tomb_n; i++) {
      if (g_heap_tomb[i] == ptr) {
        tomb = 1;
        break;
      }
    }
    heap_unlock(flags);
    if (tomb) {
      /* A double free is a pointer bug in the caller: the block is gone
       * and its pages may already belong to somebody else. */
      g_heap_double_free++;
      if (g_heap_quiet == 0) {
        kputs("[HEAP] ERROR double free of ");
        kputs_hex((UINT64)(UINTN)ptr);
        kputs("\n");
      }
    } else {
      g_heap_foreign_free++;
      if (g_heap_quiet == 0) {
        kputs("[HEAP] ERROR kfree of a pointer the heap never handed out: ");
        kputs_hex((UINT64)(UINTN)ptr);
        kputs("\n");
      }
    }
    return;
  }
  mm_heap_unmap((UINT64)(UINTN)rec->ptr - MM_HEAP_BASE, (UINT32)rec->pages);
  rec->magic = 0u;
  rec->ptr = 0;
  rec->pages = 0;

  /* Remember the release so a second free of the same pointer is reported
   * as the double free it is. */
  if (g_heap_tomb_n < HEAP_TOMB_MAX) {
    g_heap_tomb[g_heap_tomb_n++] = ptr;
  } else {
    for (i = 1; i < HEAP_TOMB_MAX; i++) {
      g_heap_tomb[i - 1u] = g_heap_tomb[i];
    }
    g_heap_tomb[HEAP_TOMB_MAX - 1u] = ptr;
  }
  heap_unlock(flags);
}

void kfree_ptr(void **pp) {
  if (pp == 0) {
    return;
  }
  if (*pp != 0) {
    kfree(*pp);
    *pp = 0; /* the caller's pointer must not keep pointing at freed pages */
  }
}

UINT32 kalloc_pages(const void *ptr) {
  UINT64 i;

  if (ptr == 0) {
    return 0u;
  }
  for (i = 0; i < HEAP_MAX_ALLOCS; i++) {
    if (g_heap_recs[i].magic == HEAP_MAGIC && g_heap_recs[i].ptr == (void *)ptr) {
      return (UINT32)g_heap_recs[i].pages;
    }
  }
  return 0u;
}

UINT32 heap_double_free_count(void) { return g_heap_double_free; }

UINT32 heap_foreign_free_count(void) { return g_heap_foreign_free; }

void heap_selftest(void) {
  UINT64 before = pmm_free_count();
  UINT8 *p;
  UINT8 *q;
  void *holder;
  UINT64 i, after;
  UINT32 dbl_before;

  p = (UINT8 *)kmalloc(3 * MM_PAGE_SIZE); /* exactly 3 pages */
  if (p == 0) {
    kputs("[HEAP] selftest FAIL (kmalloc)\n");
    return;
  }

  /* Write a byte pattern across all 3 pages and read it back. */
  for (i = 0; i < 3 * MM_PAGE_SIZE; i++) {
    p[i] = (UINT8)((i + i / MM_PAGE_SIZE) & 0xFF);
  }
  for (i = 0; i < 3 * MM_PAGE_SIZE; i++) {
    if (p[i] != (UINT8)((i + i / MM_PAGE_SIZE) & 0xFF)) {
      kputs("[HEAP] selftest FAIL (pattern)\n");
      kfree(p);
      return;
    }
  }
  for (i = 0; i < 3; i++) {
    const UINT8 *physical = phys_to_virt(virt_to_phys(p + i * MM_PAGE_SIZE));
    if (physical[0] != (UINT8)i) {
      kputs("[HEAP] selftest FAIL (physical alias)\n");
      kfree(p);
      return;
    }
  }
  if (kalloc_pages(p) != 3u) {
    kputs("[HEAP] selftest FAIL (page count)\n");
    kfree(p);
    return;
  }

  /* Two live blocks must not share a page. */
  q = (UINT8 *)kmalloc(MM_PAGE_SIZE);
  if (q == 0 || (q >= p && q < p + 3 * MM_PAGE_SIZE)) {
    kputs("[HEAP] selftest FAIL (overlap)\n");
    kfree(p);
    if (q != 0) {
      kfree(q);
    }
    return;
  }
  q[0] = 0x5A;
  kfree(q);

  /* kfree_ptr must clear the caller's pointer: a freed block that is still
   * reachable is a use-after-free waiting to happen. */
  holder = p;
  kfree_ptr(&holder);
  if (holder != 0) {
    kputs("[HEAP] selftest FAIL (kfree_ptr left the pointer)\n");
    return;
  }

  /* Releasing the same block again must be reported, not silently
   * accepted. */
  dbl_before = heap_double_free_count();
  g_heap_quiet = 1;
  kfree(p);
  g_heap_quiet = 0;
  if (heap_double_free_count() != dbl_before + 1u) {
    kputs("[HEAP] selftest FAIL (double free not reported)\n");
    return;
  }

  after = pmm_free_count();
  if (after == before) {
    kputs("[HEAP] selftest PASS\n");
  } else {
    kputs("[HEAP] selftest FAIL (leak)\n");
  }
}
