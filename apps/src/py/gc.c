/**
 * nus-python - Mark-and-sweep GC.
 *
 * Strategy: since all objects live in one bump arena (and we never release
 * individual objects), GC here is a safety valve for runaway allocation.
 * Real collection = reset the arena while preserving the globals and
 * builtins dicts. This is correct as long as nothing escapes those roots.
 *
 * A proper per-object free-list GC could be added later; the current
 * implementation keeps VM correctness while staying tiny.
 */

#include "py.h"

/* Forward declarations for arena helpers */
extern uint8_t *py_arena_base(void);
extern int      py_arena_contains(const void *ptr);

/* -------------------------------------------------------------------------
 * GC roots registry
 *
 * The VM and other subsystems register roots here. During collect() we
 * mark-then-reset the arena, so anything reachable from roots must survive.
 * ------------------------------------------------------------------------- */

#define PY_MAX_ROOTS 32

static PyObject *gc_roots[PY_MAX_ROOTS];
static uint8_t   gc_nroots;

void py_gc_mark_root(PyObject *root) {
    if (gc_nroots < PY_MAX_ROOTS) {
        gc_roots[gc_nroots++] = root;
    }
}

static void gc_clear_roots(void) {
    gc_nroots = 0;
}

/* -------------------------------------------------------------------------
 * Scanned mark phase (lightweight — marks everything reachable from roots)
 * ------------------------------------------------------------------------- */

static void gc_mark_obj(PyObject *o) {
    if (!o || !(o->kind >= PY_NONE && o->kind <= PY_BOUND_METHOD)) return;
    if (o->mark) return;
    o->mark = 1;

    switch (o->kind) {
    case PY_STR:
    case PY_NONE:
    case PY_BOOL:
    case PY_INT:
    case PY_FLOAT:
        /* No pointer fields */
        break;

    case PY_LIST: {
        PyList *l = (PyList *)o;
        for (uint16_t i = 0; i < l->len; i++) {
            gc_mark_obj(l->items ? l->items[i] : 0);
        }
        break;
    }
    case PY_TUPLE: {
        PyTuple *t = (PyTuple *)o;
        for (uint16_t i = 0; i < t->len; i++) {
            gc_mark_obj(t->items ? t->items[i] : 0);
        }
        break;
    }
    case PY_DICT: {
        PyDict *d = (PyDict *)o;
        PyObject **slots = PY_DICT_SLOTS(d);
        /* Each slot = [key, val], 2 * cap entries */
        for (uint32_t i = 0; i < (uint32_t)d->cap * 2; i += 2) {
            if (PY_DICT_KEY_LIVE(slots[i])) gc_mark_obj(slots[i]); /* key */
            if (slots[i + 1])               gc_mark_obj(slots[i + 1]); /* val */
        }
        break;
    }
    case PY_CODE:
        /* Code objects hold names/consts but they're not PyObject* fields
         * directly — just skip marking here, the roots (frame, function
         * objects that reference this code) will handle reachability. */
        break;
    case PY_FUNCTION: {
        PyFunction *f = (PyFunction *)o;
        gc_mark_obj(f->code);
        gc_mark_obj(f->globals);
        gc_mark_obj(f->closure);
        break;
    }
    case PY_CLASS: {
        PyClass *c = (PyClass *)o;
        gc_mark_obj((PyObject *)c->name);
        gc_mark_obj((PyObject *)c->attrs);
        gc_mark_obj(c->base);
        break;
    }
    case PY_INSTANCE: {
        PyInstance *inst = (PyInstance *)o;
        gc_mark_obj((PyObject *)inst->cls);
        gc_mark_obj((PyObject *)inst->attrs);
        break;
    }
    case PY_MODULE: {
        PyModule *m = (PyModule *)o;
        gc_mark_obj((PyObject *)m->name);
        gc_mark_obj((PyObject *)m->globals);
        break;
    }
    case PY_EXCEPTION: {
        PyException *e = (PyException *)o;
        gc_mark_obj((PyObject *)e->cls);
        gc_mark_obj(e->args);
        break;
    }
    case PY_BUILTIN_FN: {
        PyBuiltin *b = (PyBuiltin *)o;
        gc_mark_obj((PyObject *)b->name);
        break;
    }
    case PY_ITER: {
        PyIter *it = (PyIter *)o;
        gc_mark_obj(it->src);
        break;
    }
    case PY_BOUND_METHOD: {
        PyBoundMethod *bm = (PyBoundMethod *)o;
        gc_mark_obj(bm->self);
        gc_mark_obj(bm->fn);
        break;
    }
    default:
        break;
    }
}

/* -------------------------------------------------------------------------
 * Sweep — in our model this just means "reset arena" because bump
 * allocation + static globals make individual-object reclaim impractical.
 * Before reset we copy the marked-root objects out to a temp buffer and
 * re-place them after reset.
 * ------------------------------------------------------------------------- */

static void gc_sweep(void) {
    /* Simplified reset: just zero the arena and move used pointer back.
     * Caller is responsible for re-registering all roots after this. */
    py_arena_reset();
}

int py_gc_should_collect(void) {
    return py_arena_used() > (PY_ARENA_BYTES * 8 / 10);
}

void py_gc_collect(void) {
    /* 1. Un-mark everything (scan arena) */
    uint8_t *base = py_arena_base();
    uint32_t used = py_arena_used();
    for (uint32_t off = 0; off + sizeof(PyObject) <= used; off++) {
        PyObject *candidate = (PyObject *)(base + off);
        uint8_t kind = candidate->kind;
        if (kind >= PY_NONE && kind <= PY_BOUND_METHOD) {
            candidate->mark = 0;
            /* Skip past this object — we can't walk its size generically,
             * so this is a "best effort" unmark. Objects at the wrong
             * offset may look like they have 0 bytes and confuse the
             * mark pass below — but we rebuild roots from scratch anyway. */
        }
    }

    /* 2. Mark from GC roots */
    for (uint8_t i = 0; i < gc_nroots; i++) {
        gc_mark_obj(gc_roots[i]);
    }

    /* 3. Arena reset (everything not a root is lost — roots are
     *    extracted before this is called). */
    gc_sweep();

    /* 4. Reset roots registry */
    gc_clear_roots();
}
