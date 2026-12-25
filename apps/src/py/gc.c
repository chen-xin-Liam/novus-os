/**
 * nus-python - object arena "GC" (deliberately not a collector).
 *
 * Every Py* object lives in one bump arena and no allocation is ever released
 * individually. A real collector would have to know each object's size to walk
 * them; PyObject carries no size field, so a mark phase can mark but a sweep
 * can neither move a live object (pointers into it are not tracked) nor skip
 * past a dead one (the next object's offset is unknown).
 *
 * What this file used to do is worth recording, because it was the worst kind
 * of failure — silent, and it happened mid-program:
 *
 *   py_gc_should_collect() fired once 80% of the arena was in use, and every
 *   allocation went through maybe_collect(). collect() then unset `mark` on
 *   whatever 8-byte-aligned-looking bytes it found, marked from a root array
 *   that nothing ever registered into (gc_nroots was always 0), and finally
 *   called py_arena_reset() — zeroing the *entire* arena. The globals dict,
 *   builtins dict, every function object and every live string were gone, and
 *   the VM kept running on zeroed memory. A 600-line script that built a
 *   ~210 KB string died with "vm rc=-1" and printed nothing.
 *
 * The honest model is therefore: the arena only grows, and when it is full the
 * allocation reports failure (py_arena_oom()) which the VM raises as
 * MemoryError. py_arena_reset() is reserved for a full interpreter restart
 * (py_vm_clear). py_gc_mark_root() is kept so a future size-aware collector has
 * somewhere to register roots; nothing calls it today.
 */

#include "py.h"

#define PY_MAX_ROOTS 32

static PyObject *gc_roots[PY_MAX_ROOTS];
static uint8_t   gc_nroots;

void py_gc_mark_root(PyObject *root) {
    if (gc_nroots < PY_MAX_ROOTS) {
        gc_roots[gc_nroots++] = root;
    }
}

/* Nothing can be reclaimed while a program is running: dropping any object
 * hands the VM a pointer into memory it no longer owns. */
void py_gc_collect(void) {
}

/* Never "collect" because the arena is filling up — collecting would destroy
 * live objects, and the arena reports exhaustion by itself. */
int py_gc_should_collect(void) {
    return 0;
}
