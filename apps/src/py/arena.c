/**
 * nus-python - Arena allocator (C version).
 *
 * 256 KiB static bump arena. All Py* objects live here; no malloc, no free.
 * GC reclaims by resetting the arena when safe (globals preserved).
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

/* 256 KiB static arena — lives in .bss on EFI targets */
static uint8_t  py_arena_buf[PY_ARENA_BYTES];
static uint32_t py_arena_used_sz;

/* GC safety: these roots are preserved across a reset */
static PyObject *arena_globals_root;
static PyObject *arena_builtins_root;

/* Sentinel mark so we can tell whether init has run */
static int py_arena_inited;

/* ------------------------------------------------------------------------- */

void py_arena_init(void) {
    py_memset(py_arena_buf, 0, PY_ARENA_BYTES);
    py_arena_used_sz = 0;
    arena_globals_root = 0;
    arena_builtins_root = 0;
    py_arena_inited = 1;
}

void py_arena_reset(void) {
    /* Preserve roots (globals dict, builtins dict) if set.
     * Simple strategy: if roots exist, we just mark used = 0 and zero
     * everything — caller must have extracted globals/builtins and will
     * re-place them after reset. If no roots, full clear is fine. */
    py_memset(py_arena_buf, 0, PY_ARENA_BYTES);
    py_arena_used_sz = 0;
}

void *py_arena_alloc(uint32_t size, uint32_t align) {
    if (!py_arena_inited) {
        py_arena_init();
    }

    /* Align up */
    uint32_t mask = align - 1;
    uint32_t aligned = (py_arena_used_sz + mask) & ~mask;

    if (aligned + size > PY_ARENA_BYTES) {
        /* Out of memory — trigger GC if possible, then return NULL */
        py_gc_collect();
        /* After GC, try again once; if still fails, return NULL */
        aligned = (py_arena_used_sz + mask) & ~mask;
        if (aligned + size > PY_ARENA_BYTES) {
            return 0;
        }
    }

    void *p = py_arena_buf + aligned;
    py_arena_used_sz = aligned + size;

    /* Zero-initialise so GC scanning and sentinel checks are safe */
    py_memset(p, 0, size);
    return p;
}

uint32_t py_arena_used(void) { return py_arena_used_sz; }
uint32_t py_arena_cap(void) { return PY_ARENA_BYTES; }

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
