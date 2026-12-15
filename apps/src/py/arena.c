/**
 * nus-python - Arena allocator (C version).
 *
 * One big bump arena. All Py* objects live here; no malloc, no free.
 *
 * There is deliberately no "collect" path: PyObject has no size field, so a
 * collector can neither move a live object nor know where the next one starts,
 * which leaves "reset the whole arena" as the only thing a sweep could do —
 * and that destroys every live object (globals, functions, strings) at once.
 * The arena used to do exactly that at 80% and on exhaustion, and any script
 * that allocated ~200 KiB lost the rest of its state. Now allocation either
 * succeeds or reports failure through py_arena_oom(); the VM turns that into
 * MemoryError. py_arena_reset() stays for a full interpreter restart only.
 *
 * Uses freestanding memcpy/memset from kernel.h.
 */

#include "py.h"

/* Provide a minimal memcpy/memset/memcmp for -nostdlib builds.
 * These are defined in kernel/kernel.h but our .c files don't include it —
 * keep them local to avoid cross-header coupling. */

static void *py_memcpy(void *dst, const void *src, uint64_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (n--) *d++ = *s++;
    return dst;
}

static void *py_memset(void *dst, int c, uint64_t n) {
    uint8_t *d = (uint8_t *)dst;
    uint8_t b = (uint8_t)c;
    while (n--) *d++ = b;
    return dst;
}

static int py_memcmp(const void *a, const void *b, uint64_t n) {
    const uint8_t *pa = (const uint8_t *)a;
    const uint8_t *pb = (const uint8_t *)b;
    while (n--) {
        if (*pa != *pb) return (int)*pa - (int)*pb;
        pa++; pb++;
    }
    return 0;
}

/* ------------------------------------------------------------------------- */

/* 256 KiB static arena — lives in .bss on EFI targets, so it is part of the
 * boot image; see PY_ARENA_BYTES for why it stays that size. */
static uint8_t  py_arena_buf[PY_ARENA_BYTES];
static uint32_t py_arena_used_sz;

/* GC safety: these roots are preserved across a reset */
static PyObject *arena_globals_root;
static PyObject *arena_builtins_root;

/* Set when an allocation could not be served. Sticky until the VM reports it
 * (py_arena_clear_oom) so an allocation failure cannot be lost between the
 * allocator and the next instruction boundary. */
static int py_arena_oom_flag;

/* Sentinel mark so we can tell whether init has run */
static int py_arena_inited;

/* ------------------------------------------------------------------------- */

void py_arena_init(void) {
    py_memset(py_arena_buf, 0, PY_ARENA_BYTES);
    py_arena_used_sz = 0;
    arena_globals_root = 0;
    arena_builtins_root = 0;
    py_arena_oom_flag = 0;
    py_arena_inited = 1;
}

void py_arena_reset(void) {
    /* Full interpreter restart only: every object in the arena is dropped and
     * every pointer handed out before this call becomes stale. Nothing in the
     * running-VM path may call this — see the file comment. */
    py_memset(py_arena_buf, 0, PY_ARENA_BYTES);
    py_arena_used_sz = 0;
    py_arena_oom_flag = 0;
}

void *py_arena_alloc(uint32_t size, uint32_t align) {
    if (!py_arena_inited) {
        py_arena_init();
    }

    /* Align up */
    uint32_t mask = align - 1;
    uint32_t aligned = (py_arena_used_sz + mask) & ~mask;

    if (aligned + size > PY_ARENA_BYTES) {
        /* Out of memory. Nothing in the arena can be reclaimed safely (see the
         * file comment), so report it and hand back NULL; callers upstream turn
         * the sticky flag into MemoryError. */
        py_arena_oom_flag = 1;
        return 0;
    }

    void *p = py_arena_buf + aligned;
    py_arena_used_sz = aligned + size;

    /* Zero-initialise so GC scanning and sentinel checks are safe */
    py_memset(p, 0, size);
    return p;
}

uint32_t py_arena_used(void) { return py_arena_used_sz; }
uint32_t py_arena_cap(void) { return PY_ARENA_BYTES; }

int py_arena_oom(void) { return py_arena_oom_flag; }
void py_arena_clear_oom(void) { py_arena_oom_flag = 0; }

/* -------------------------------------------------------------------------
 * Internal helpers used by obj.c
 * ------------------------------------------------------------------------- */

void py_arena_set_globals_root(PyObject *g) { arena_globals_root = g; }
void py_arena_set_builtins_root(PyObject *b) { arena_builtins_root = b; }
PyObject *py_arena_get_globals_root(void) { return arena_globals_root; }
PyObject *py_arena_get_builtins_root(void) { return arena_builtins_root; }

int py_arena_contains(const void *ptr) {
    const uint8_t *p = (const uint8_t *)ptr;
    return p >= py_arena_buf && p < py_arena_buf + PY_ARENA_BYTES;
}

uint8_t *py_arena_base(void) { return py_arena_buf; }

/* Expose memcpy/memset/memcmp to other .c files via weak symbols so they
 * don't need kernel.h — and the linker picks the kernel's version when
 * available. Attribute must precede the return type for both gcc and clang. */
__attribute__((weak))
void *memcpy(void *dst, const void *src, uint64_t n) { return py_memcpy(dst, src, n); }
__attribute__((weak))
void *memset(void *dst, int c, uint64_t n) { return py_memset(dst, c, n); }
__attribute__((weak))
int memcmp(const void *a, const void *b, uint64_t n) { return py_memcmp(a, b, n); }
