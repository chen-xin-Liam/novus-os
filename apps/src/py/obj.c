/**
 * nus-python - Complete object model implementation.
 *
 * Provides constructors, identity, reference counting, string hashing,
 * list/dict/set ops, attribute/subscript access, number ops and iteration
 * helpers. All allocation goes through py_arena_alloc(); the arena never
 * reclaims, so every constructor returns NULL when it is full and the VM turns
 * that into MemoryError.
 *
 * Compiles with -ffreestanding -fno-builtin -nostdlib.
 */

#include "py.h"

/* Explicit declarations for weak memcpy/memset/memcmp provided by arena.c */
extern void *memcpy(void *dst, const void *src, uint64_t n);
extern void *memset(void *dst, int c, uint64_t n);
extern int   memcmp(const void *a, const void *b, uint64_t n);

/* Forward declarations for arena helpers */
extern uint8_t *py_arena_base(void);
extern int      py_arena_contains(const void *ptr);

/* -------------------------------------------------------------------------
 * Utility: check GC before allocating
 * ------------------------------------------------------------------------- */

static inline void maybe_collect(void) {
    if (py_gc_should_collect()) py_gc_collect();
}

/* -------------------------------------------------------------------------
 * Simple double helpers (no libm in freestanding mode)
 * ------------------------------------------------------------------------- */

static double py_floor(double x) {
    int64_t i = (int64_t)x;
    double d = (double)i;
    if (x < 0.0 && d != x) d -= 1.0;
    return d;
}

static double py_fmod(double x, double y) {
    /* x - floor(x/y) * y */
    double q = x / y;
    double fx = py_floor(q);
    return x - fx * y;
}

static inline double ipow_impl(double base, int64_t exp) {
    if (exp == 0) return 1.0;
    if (exp < 0) return 1.0 / ipow_impl(base, -exp);
    double r = 1.0;
    while (exp > 0) {
        if (exp & 1) r *= base;
        base *= base;
        exp >>= 1;
    }
    return r;
}

/* No libm here, so ln/exp are hand-rolled; py_pow_double() feeds them into
 * `exp(y * ln(x))`. Accuracy is a few ulp over the ranges the tests use
 * (|error| < 1e-12 relative), which is far below the 6 decimals print() shows. */
static double py_log(double x) {
    union { double d; uint64_t u; } bits;
    bits.d = x;
    int e = (int)((bits.u >> 52) & 0x7FF) - 1023;
    /* keep the mantissa in [1, 2) by restoring the implicit leading one */
    bits.u = (bits.u & 0x000FFFFFFFFFFFFFull) | 0x3FF0000000000000ull;
    double m = bits.d;
    if (m > 1.4142135623730951) { m *= 0.5; e += 1; }  /* |z| <= 1/3 */
    double z = (m - 1.0) / (m + 1.0);
    double z2 = z * z;
    double sum = 0.0, term = z;
    /* ln(m) = 2 * atanh(z) = 2 * (z + z^3/3 + z^5/5 + ...) */
    for (int k = 1; k <= 23; k += 2) {
        sum += term / (double)k;
        term *= z2;
    }
    return 2.0 * sum + (double)e * 0.693147180559945309417;
}

static double py_exp(double y) {
    const double LN2 = 0.693147180559945309417;
    if (y > 709.0) return 1.0e308 * 10.0;   /* inf; caller turns this into
                                             * OverflowError when it matters */
    if (y < -708.0) return 0.0;
    double k = py_floor(y / LN2 + 0.5);
    double r = y - k * LN2;                 /* |r| <= ln2 / 2 */
    double sum = 1.0, term = 1.0;
    for (int i = 1; i <= 14; i++) {
        term *= r / (double)i;
        sum += term;
    }
    int ki = (int)k;
    if (ki < -1022) return 0.0;             /* below the smallest normal */
    union { double d; uint64_t u; } scale;
    scale.u = (uint64_t)(ki + 1023) << 52;  /* 2^k */
    return sum * scale.d;
}

/* x ** y in double. `*err` becomes non-zero where CPython raises or returns a
 * complex, so the caller never has to guess from a NULL result. */
static double py_pow_double(double base, double e, int *err) {
    if (e == 0.0) return 1.0;               /* 0.0 ** 0 == 1.0 */
    if (base == 0.0) {
        if (e < 0.0) { *err = PY_NUM_ZDIV; return 0.0; }
        return 0.0;
    }
    double fl = py_floor(e);
    if (fl == e && fl > -9.2e18 && fl < 9.2e18) {
        return ipow_impl(base, (int64_t)e); /* integral exponent: exact-ish */
    }
    if (base < 0.0) { *err = PY_NUM_COMPLEX; return 0.0; }
    double r = py_exp(e * py_log(base));
    if (r > 1.0e308 * 10.0) *err = PY_NUM_OVERFLOW;
    return r;
}

/* Signed 64-bit multiply that reports overflow instead of wrapping (C says a
 * signed overflow is UB, so the check is done in unsigned arithmetic). */
static int mul_i64(int64_t x, int64_t y, int64_t *out) {
    int neg = (x < 0) != (y < 0);
    uint64_t ux = (x < 0) ? (~(uint64_t)x + 1u) : (uint64_t)x;
    uint64_t uy = (y < 0) ? (~(uint64_t)y + 1u) : (uint64_t)y;
    uint64_t p;
    if (ux != 0 && uy > 0xFFFFFFFFFFFFFFFFull / ux) return 0;
    p = ux * uy;
    if (neg) {
        if (p > 0x8000000000000000ull) return 0;
        *out = (int64_t)(~p + 1u);
    } else {
        if (p > 0x7FFFFFFFFFFFFFFFull) return 0;
        *out = (int64_t)p;
    }
    return 1;
}

/* Exact int64 power. Returns 0 when the result does not fit, so `2 ** 100`
 * reports OverflowError instead of being cast from a double (which used to
 * yield INT64_MIN). */
static int ipow_i64(int64_t base, int64_t e, int64_t *out) {
    int64_t r = 1;
    while (e > 0) {
        if (e & 1) {
            if (!mul_i64(r, base, &r)) return 0;
        }
        e >>= 1;
        if (e && !mul_i64(base, base, &base)) return 0;
    }
    *out = r;
    return 1;
}

/* -------------------------------------------------------------------------
 * Singletons
 * ------------------------------------------------------------------------- */

PyObject *PY_NONE_OBJ  = 0;
PyObject *PY_TRUE_OBJ  = 0;
PyObject *PY_FALSE_OBJ = 0;

PyObject *py_none(void) {
    if (!PY_NONE_OBJ) {
        maybe_collect();
        PyObject *p = (PyObject *)py_arena_alloc(sizeof(PyObject), 8);
        if (!p) return 0;
        p->kind   = PY_NONE;
        p->mark   = 0;
        p->refcnt = 1;
        PY_NONE_OBJ = p;
    }
    return PY_NONE_OBJ;
}

PyObject *py_true(void) {
    if (!PY_TRUE_OBJ) {
        maybe_collect();
        PyObject *p = (PyObject *)py_arena_alloc(sizeof(PyObject), 8);
        if (!p) return 0;
        p->kind   = PY_BOOL;
        p->mark   = 0;
        p->refcnt = 1;
        PY_TRUE_OBJ = p;
    }
    return PY_TRUE_OBJ;
}

PyObject *py_false(void) {
    if (!PY_FALSE_OBJ) {
        maybe_collect();
        PyObject *p = (PyObject *)py_arena_alloc(sizeof(PyObject), 8);
        if (!p) return 0;
        p->kind   = PY_BOOL;
        p->mark   = 0;
        p->refcnt = 1;
        PY_FALSE_OBJ = p;
    }
    return PY_FALSE_OBJ;
}

/* -------------------------------------------------------------------------
 * Constructors
 * ------------------------------------------------------------------------- */

PyObject *py_bool_new(int b) {
    if (b) return py_true();
    return py_false();
}

PyObject *py_int_new(int64_t n) {
    maybe_collect();
    PyInt *o = (PyInt *)py_arena_alloc(sizeof(PyInt), 8);
    if (!o) return 0;   /* arena exhausted: caller raises MemoryError */
    o->ob.kind   = PY_INT;
    o->ob.refcnt = 1;
    o->value     = n;
    return (PyObject *)o;
}

PyObject *py_float_new(double d) {
    maybe_collect();
    PyFloat *o = (PyFloat *)py_arena_alloc(sizeof(PyFloat), 8);
    if (!o) return 0;   /* arena exhausted: caller raises MemoryError */
    o->ob.kind   = PY_FLOAT;
    o->ob.refcnt = 1;
    o->value     = d;
    return (PyObject *)o;
}

PyObject *py_str_new(const uint8_t *buf, uint16_t len) {
    maybe_collect();
    uint32_t size = (uint32_t)sizeof(PyStr) + (uint32_t)len + 1;
    PyStr *o = (PyStr *)py_arena_alloc(size, 8);
    if (!o) return 0;   /* arena exhausted: caller raises MemoryError */
    o->ob.kind   = PY_STR;
    o->ob.refcnt = 1;
    o->len       = len;
    o->hash      = py_str_hash(buf, len);
    if (len && buf) {
        memcpy(o->data, buf, len);
    }
    o->data[len] = 0; /* NUL terminator */
    return (PyObject *)o;
}

PyObject *py_list_new(void) {
    maybe_collect();
    PyList *o = (PyList *)py_arena_alloc(sizeof(PyList), 8);
    if (!o) return 0;   /* arena exhausted: caller raises MemoryError */
    o->ob.kind   = PY_LIST;
    o->ob.refcnt = 1;
    o->len       = 0;
    o->cap       = PY_DICT_INIT_CAP;
    o->items     = (PyObject **)py_arena_alloc(
                       (uint32_t)PY_DICT_INIT_CAP * 8, 8);
    if (!o->items) return 0;   /* arena exhausted */
    return (PyObject *)o;
}

PyObject *py_dict_new(void) {
    maybe_collect();
    PyDict *o = (PyDict *)py_arena_alloc((uint32_t)sizeof(PyDict), 8);
    if (!o) return 0;   /* arena exhausted: caller raises MemoryError */
    o->ob.kind   = PY_DICT;
    o->ob.refcnt = 1;
    o->len       = 0;
    o->cap       = PY_DICT_INIT_CAP;
    o->tombs     = 0;
    o->slots     = (PyObject **)py_arena_alloc(PY_DICT_INIT_CAP * 2 * 8, 8);
    o->order     = (PyObject **)py_arena_alloc(PY_DICT_INIT_CAP * 8, 8);
    /* A dict that cannot even hold its first bucket must not come back as a
     * usable object: entries stored into a cap-0 dict were silently dropped. */
    if (!o->slots || !o->order) return 0;
    return (PyObject *)o;
}

PyObject *py_tuple_new(PyObject **items, uint16_t len) {
    maybe_collect();
    PyTuple *o = (PyTuple *)py_arena_alloc(sizeof(PyTuple), 8);
    if (!o) return 0;   /* arena exhausted: caller raises MemoryError */
    o->ob.kind   = PY_TUPLE;
    o->ob.refcnt = 1;
    o->len       = len;
    if (len && items) {
        o->items = (PyObject **)py_arena_alloc((uint32_t)len * 8, 8);
        if (!o->items) return 0;   /* arena exhausted */
        memcpy(o->items, items, (uint64_t)len * 8);
    } else {
        o->items = 0;
    }
    return (PyObject *)o;
}

PyObject *py_set_new(void) {
    maybe_collect();
    /* A set is a dict with key-only use: it needs the same separate slot
     * array, otherwise rehashing would run past its allocation. */
    PyDict *o = (PyDict *)py_arena_alloc((uint32_t)sizeof(PyDict), 8);
    if (!o) return 0;   /* arena exhausted: caller raises MemoryError */
    o->ob.kind   = PY_SET;
    o->ob.refcnt = 1;
    o->len       = 0;
    o->cap       = PY_DICT_INIT_CAP;
    o->tombs     = 0;
    o->slots     = (PyObject **)py_arena_alloc(PY_DICT_INIT_CAP * 2 * 8, 8);
    o->order     = (PyObject **)py_arena_alloc(PY_DICT_INIT_CAP * 8, 8);
    if (!o->slots || !o->order) return 0;   /* arena exhausted */
    return (PyObject *)o;
}

PyObject *py_code_new(const uint8_t *bc, uint32_t bc_len,
                      PyObject **consts, uint16_t nconsts,
                      PyObject **names, uint16_t nnames,
                      PyObject **varnames, uint16_t nvarnames) {
    maybe_collect();
    uint32_t ptr_arrays_size = ((uint32_t)nconsts +
                                (uint32_t)nnames +
                                (uint32_t)nvarnames) * 8;
    uint32_t size = (uint32_t)sizeof(PyCode) + bc_len + ptr_arrays_size;
    PyCode *o = (PyCode *)py_arena_alloc(size, 8);
    if (!o) return 0;   /* arena exhausted: caller raises MemoryError */
    o->ob.kind     = PY_CODE;
    o->ob.refcnt   = 1;
    o->bc_len      = bc_len;
    o->nconsts     = nconsts;
    o->nnames      = nnames;
    o->nvarnames   = nvarnames;
    o->ncellvars   = 0;
    o->nfreevars   = 0;
    o->nargs       = 0;
    o->vararg      = 0xFFFF;   /* no `*args` — a zero here would point at locals[0] */
    o->kwarg       = 0xFFFF;

    uint8_t *p = (uint8_t *)(o + 1);
    if (bc_len && bc) {
        memcpy(p, bc, bc_len);
    }
    p += bc_len;
    if (nconsts && consts) memcpy(p, consts, (uint64_t)nconsts * 8);
    p += (uint32_t)nconsts * 8;
    if (nnames && names) memcpy(p, names, (uint64_t)nnames * 8);
    p += (uint32_t)nnames * 8;
    if (nvarnames && varnames) memcpy(p, varnames, (uint64_t)nvarnames * 8);

    return (PyObject *)o;
}

PyObject *py_function_new(PyCode *code, PyObject *globals) {
    maybe_collect();
    PyFunction *o = (PyFunction *)py_arena_alloc(sizeof(PyFunction), 8);
    if (!o) return 0;   /* arena exhausted: caller raises MemoryError */
    o->ob.kind   = PY_FUNCTION;
    o->ob.refcnt = 1;
    o->code      = (PyObject *)code;
    o->globals   = globals;
    o->closure   = 0;
    o->module    = 0;
    o->defaults  = 0;
    o->flags     = 0;
    return (PyObject *)o;
}

PyObject *py_class_new(PyStr *name, PyObject *base) {
    maybe_collect();
    PyClass *o = (PyClass *)py_arena_alloc(sizeof(PyClass), 8);
    if (!o) return 0;   /* arena exhausted: caller raises MemoryError */
    o->ob.kind   = PY_CLASS;
    o->ob.refcnt = 1;
    o->name      = name;
    o->attrs     = (PyDict *)py_dict_new();
    if (!o->attrs) return 0;   /* arena exhausted */
    o->base      = base;
    return (PyObject *)o;
}

PyObject *py_instance_new(PyClass *cls) {
    maybe_collect();
    PyInstance *o = (PyInstance *)py_arena_alloc(sizeof(PyInstance), 8);
    if (!o) return 0;   /* arena exhausted: caller raises MemoryError */
    o->ob.kind   = PY_INSTANCE;
    o->ob.refcnt = 1;
    o->cls       = cls;
    o->attrs     = (PyDict *)py_dict_new();
    if (!o->attrs) return 0;   /* arena exhausted */
    return (PyObject *)o;
}

PyObject *py_module_new(PyStr *name) {
    maybe_collect();
    PyModule *o = (PyModule *)py_arena_alloc(sizeof(PyModule), 8);
    if (!o) return 0;   /* arena exhausted: caller raises MemoryError */
    o->ob.kind   = PY_MODULE;
    o->ob.refcnt = 1;
    o->name      = name;
    o->globals   = (PyDict *)py_dict_new();
    if (!o->globals) return 0;   /* arena exhausted */
    return (PyObject *)o;
}

PyObject *py_exception_new(PyClass *cls, PyObject *args) {
    maybe_collect();
    PyException *o = (PyException *)py_arena_alloc(sizeof(PyException), 8);
    if (!o) return 0;   /* arena exhausted: caller raises MemoryError */
    o->ob.kind   = PY_EXCEPTION;
    o->ob.refcnt = 1;
    o->cls       = cls;
    o->args      = args;
    return (PyObject *)o;
}

PyObject *py_builtin_new(PyStr *name, PyBuiltinFn fn) {
    maybe_collect();
    PyBuiltin *o = (PyBuiltin *)py_arena_alloc(sizeof(PyBuiltin), 8);
    if (!o) return 0;   /* arena exhausted: caller raises MemoryError */
    o->ob.kind   = PY_BUILTIN_FN;
    o->ob.refcnt = 1;
    o->name      = name;
    o->fn        = fn;
    o->flags     = 0;
    return (PyObject *)o;
}

PyObject *py_bound_method_new(PyObject *self, uint16_t meth) {
    maybe_collect();
    PyBoundMethod *o = (PyBoundMethod *)py_arena_alloc(sizeof(PyBoundMethod), 8);
    if (!o) return 0;   /* arena exhausted: caller raises MemoryError */
    o->ob.kind   = PY_BOUND_METHOD;
    o->ob.refcnt = 1;
    o->self      = self;
    o->fn        = 0;
    o->meth      = meth;
    return (PyObject *)o;
}

PyObject *py_bound_method_new_fn(PyObject *self, PyObject *fn) {
    maybe_collect();
    PyBoundMethod *o = (PyBoundMethod *)py_arena_alloc(sizeof(PyBoundMethod), 8);
    if (!o) return 0;   /* arena exhausted: caller raises MemoryError */
    o->ob.kind   = PY_BOUND_METHOD;
    o->ob.refcnt = 1;
    o->self      = self;
    o->fn        = fn;
    o->meth      = PYBM_USER;
    return (PyObject *)o;
}

/* -------------------------------------------------------------------------
 * Exception matching — `except <cls>` decides whether the handler runs.
 *
 * The raised object is normally a PyException, but `raise SomeClass` leaves the
 * class itself on the stack, so both shapes are accepted. `cls` may also be a
 * tuple of classes (`except (ValueError, TypeError):`).
 * ------------------------------------------------------------------------- */

static int class_chain_has(PyClass *have, PyClass *want) {
    PyObject *p = (PyObject *)have;
    for (int guard = 0; guard < 32 && p; guard++) {
        if (p == (PyObject *)want) return 1;
        if (p->kind != PY_CLASS) break;
        p = ((PyClass *)p)->base;
    }
    return 0;
}

static int exc_type_matches(PyObject *type, PyObject *cls) {
    if (!type || !cls) return 0;
    if (cls->kind == PY_TUPLE) {
        PyTuple *t = (PyTuple *)cls;
        for (uint16_t i = 0; i < t->len; i++)
            if (exc_type_matches(type, t->items[i])) return 1;
        return 0;
    }
    if (cls->kind != PY_CLASS) return 0;
    if (type->kind == PY_CLASS) {
        if (class_chain_has((PyClass *)type, (PyClass *)cls)) return 1;
        /* Two classes created independently (a user-defined `class MyError`
         * built by BUILD_CLASS vs. the builtin) still describe the same type
         * when their names agree. */
        PyStr *a = ((PyClass *)type)->name;
        PyStr *b = ((PyClass *)cls)->name;
        if (a && b && a->len == b->len && a->len > 0 &&
            memcmp(a->data, b->data, a->len) == 0) return 1;
    }
    return 0;
}

int py_exception_matches(PyObject *exc, PyObject *cls) {
    if (!exc || !cls) return 0;
    if (exc->kind == PY_EXCEPTION) return exc_type_matches((PyObject *)((PyException *)exc)->cls, cls);
    if (exc->kind == PY_CLASS)     return exc_type_matches(exc, cls);
    return 0;
}

/* -------------------------------------------------------------------------
 * Iteration — a cursor over a list / tuple / str.
 *
 * The compiler lowers `for x in <expr>` to
 *     <expr>; LOAD_NEXT; POP_JUMP_IF_NONE end; STORE x; body; JUMP back
 * so the VM owns exactly one stack slot for the loop. OP_LOAD_NEXT turns the
 * iterable it finds on top of the frame stack into a PyIter in place and then
 * advances it (see vm.c); that keeps the operand stack balanced for nested
 * loops without a separate GET_ITER opcode.
 * ------------------------------------------------------------------------- */

PyObject *py_iter_new(PyObject *src) {
    if (!src) return 0;
    switch (src->kind) {
    case PY_LIST:
    case PY_TUPLE:
    case PY_STR:
    /* A dict and a set iterate over their keys / elements in insertion order.
     * They used to be rejected here, so `for k in d:` ran zero times and
     * `f(*d)` had nothing to unpack — an empty loop that looked like a bug in
     * the body. Both share the PyDict layout, so key_at() already serves them. */
    case PY_DICT:
    case PY_SET:
        break;
    default:
        return 0;   /* not a sequence: caller treats the loop as empty */
    }
    maybe_collect();
    PyIter *o = (PyIter *)py_arena_alloc(sizeof(PyIter), 8);
    if (!o) return 0;   /* arena exhausted: caller raises MemoryError */
    o->ob.kind   = PY_ITER;
    o->ob.refcnt = 1;
    o->src       = src;
    o->idx       = 0;
    return (PyObject *)o;
}

PyObject *py_iter_next(PyObject *iter) {
    if (!iter || iter->kind != PY_ITER) return 0;
    PyIter *it = (PyIter *)iter;
    PyObject *src = it->src;
    if (!src) return 0;
    switch (src->kind) {
    case PY_LIST: {
        PyList *l = (PyList *)src;
        if (it->idx >= l->len) return 0;
        return l->items ? l->items[it->idx++] : 0;
    }
    case PY_TUPLE: {
        PyTuple *t = (PyTuple *)src;
        if (it->idx >= t->len) return 0;
        return t->items ? t->items[it->idx++] : 0;
    }
    case PY_STR: {
        PyStr *s = (PyStr *)src;
        if (it->idx >= s->len) return 0;
        /* Byte-wise, like CPython over a str with one-byte characters:
         * iterating yields fresh 1-byte strings, not ints. */
        return py_str_new(&s->data[it->idx++], 1);
    }
    case PY_DICT:
    case PY_SET: {
        /* Keys in insertion order. key_at() skips tombstones, so deleted
         * entries cost an index but never come back. */
        PyDict *d = (PyDict *)src;
        if (it->idx >= d->len) return 0;
        return py_dict_key_at(d, it->idx++);
    }
    default:
        return 0;
    }
}

/* -------------------------------------------------------------------------
 * Identity & truthiness
 * ------------------------------------------------------------------------- */

uint8_t py_kind(PyObject *o) {
    return o ? o->kind : PY_NONE;
}

int py_is_truthy(PyObject *o) {
    if (!o) return 0;
    switch (o->kind) {
    case PY_NONE:       return 0;
    case PY_BOOL:       return o == PY_TRUE_OBJ;
    case PY_INT:        return ((PyInt *)o)->value != 0;
    case PY_FLOAT:      return ((PyFloat *)o)->value != 0.0;
    case PY_STR:        return ((PyStr *)o)->len > 0;
    case PY_LIST:       return ((PyList *)o)->len > 0;
    case PY_TUPLE:      return ((PyTuple *)o)->len > 0;
    case PY_DICT:
    case PY_SET:        return ((PyDict *)o)->len > 0;
    default:            return 1;
    }
}

static int str_eq(PyStr *a, PyStr *b) {
    if (a == b) return 1;
    if (a->len != b->len) return 0;
    return memcmp(a->data, b->data, a->len) == 0;
}

int py_eq(PyObject *a, PyObject *b) {
    if (a == b) return 1;
    if (!a || !b) return 0;

    uint8_t ka = a->kind;
    uint8_t kb = b->kind;

    /* A bool is the int 0 / 1, so `0 == False` and `True == 1` are true in
     * Python. Neither side of that pair was handled below (only int/int,
     * int/float, float/float were), so both compared unequal. */
    if (ka == PY_BOOL || kb == PY_BOOL) {
        if (ka == PY_BOOL && kb == PY_BOOL) return a == b;
        PyObject *num = (ka == PY_BOOL) ? b : a;
        double nv;
        if (num->kind == PY_INT)        nv = (double)((PyInt *)num)->value;
        else if (num->kind == PY_FLOAT) nv = ((PyFloat *)num)->value;
        else return 0;                        /* bool vs str/list/... */
        PyObject *bl = (ka == PY_BOOL) ? a : b;
        return nv == ((bl == PY_TRUE_OBJ) ? 1.0 : 0.0);
    }

    /* Numeric cross-compat: int can compare with float */
    if (ka == PY_INT && kb == PY_INT) {
        return ((PyInt *)a)->value == ((PyInt *)b)->value;
    }
    if ((ka == PY_INT && kb == PY_FLOAT) || (ka == PY_FLOAT && kb == PY_INT)) {
        double da = (ka == PY_INT) ? (double)((PyInt *)a)->value
                                   : ((PyFloat *)a)->value;
        double db = (kb == PY_INT) ? (double)((PyInt *)b)->value
                                   : ((PyFloat *)b)->value;
        return da == db;
    }
    if (ka == PY_FLOAT && kb == PY_FLOAT) {
        return ((PyFloat *)a)->value == ((PyFloat *)b)->value;
    }

    if (ka == PY_STR && kb == PY_STR) {
        return str_eq((PyStr *)a, (PyStr *)b);
    }

    if (ka == PY_LIST && kb == PY_LIST) {
        PyList *la = (PyList *)a, *lb = (PyList *)b;
        if (la->len != lb->len) return 0;
        for (uint16_t i = 0; i < la->len; i++) {
            if (!py_eq(la->items[i], lb->items[i])) return 0;
        }
        return 1;
    }

    if (ka == PY_TUPLE && kb == PY_TUPLE) {
        PyTuple *ta = (PyTuple *)a, *tb = (PyTuple *)b;
        if (ta->len != tb->len) return 0;
        for (uint16_t i = 0; i < ta->len; i++) {
            if (!py_eq(ta->items[i], tb->items[i])) return 0;
        }
        return 1;
    }

    if ((ka == PY_DICT || ka == PY_SET) && (kb == PY_DICT || kb == PY_SET)) {
        if (ka != kb) return 0; /* set != dict always */
        PyDict *da = (PyDict *)a, *db = (PyDict *)b;
        if (da->len != db->len) return 0;
        if (ka == PY_SET) {
            PyObject **slots = PY_DICT_SLOTS(da);
            for (uint32_t i = 0; i < (uint32_t)da->cap * 2; i += 2) {
                if (PY_DICT_KEY_LIVE(slots[i]) && !py_dict_has(db, slots[i])) return 0;
            }
        } else {
            PyObject **slots = PY_DICT_SLOTS(da);
            for (uint32_t i = 0; i < (uint32_t)da->cap * 2; i += 2) {
                PyObject *k = slots[i], *v = slots[i + 1];
                if (!PY_DICT_KEY_LIVE(k)) continue;
                if (!py_eq(v, py_dict_get(db, k))) return 0;
            }
        }
        return 1;
    }

    return 0;
}

int py_ne(PyObject *a, PyObject *b) { return !py_eq(a, b); }

int py_cmp(PyObject *a, PyObject *b) {
    if (!a || !b) return (a == b) ? 0 : (a ? 1 : -1);
    if (a == b) return 0;

    /* True / False are bare singletons (PY_BOOL carries no value field), so
     * identity against PY_TRUE_OBJ is the value. Neither the bool/bool nor the
     * bool/number pair was handled here, so both fell through to the -1 at the
     * bottom of this function — which reads as "a < b", and made
     * sorted([True, False]) come back as [True, False]. */
    if (a->kind == PY_BOOL || b->kind == PY_BOOL) {
        if (a->kind == PY_BOOL && b->kind == PY_BOOL)
            return (a == b) ? 0 : ((a == PY_TRUE_OBJ) ? 1 : -1);
        PyObject *num = (a->kind == PY_BOOL) ? b : a;
        if (num->kind != PY_INT && num->kind != PY_FLOAT) return -1;
        double dv = (num->kind == PY_INT) ? (double)((PyInt *)num)->value
                                          : ((PyFloat *)num)->value;
        PyObject *bl = (a->kind == PY_BOOL) ? a : b;
        double bv = (bl == PY_TRUE_OBJ) ? 1.0 : 0.0;
        int r = (bv < dv) ? -1 : (bv > dv ? 1 : 0);
        return (a->kind == PY_BOOL) ? r : -r;
    }

    if (a->kind == PY_INT && b->kind == PY_INT) {
        int64_t va = ((PyInt *)a)->value;
        int64_t vb = ((PyInt *)b)->value;
        return (va < vb) ? -1 : (va > vb ? 1 : 0);
    }
    if ((a->kind == PY_INT || a->kind == PY_FLOAT) &&
        (b->kind == PY_INT || b->kind == PY_FLOAT)) {
        double da = (a->kind == PY_INT) ? (double)((PyInt *)a)->value
                                        : ((PyFloat *)a)->value;
        double db = (b->kind == PY_INT) ? (double)((PyInt *)b)->value
                                        : ((PyFloat *)b)->value;
        return (da < db) ? -1 : (da > db ? 1 : 0);
    }
    if (a->kind == PY_STR && b->kind == PY_STR) {
        PyStr *sa = (PyStr *)a, *sb = (PyStr *)b;
        uint16_t m = sa->len < sb->len ? sa->len : sb->len;
        int r = memcmp(sa->data, sb->data, m);
        if (r) return (r < 0) ? -1 : 1;
        return (sa->len < sb->len) ? -1 : (sa->len > sb->len ? 1 : 0);
    }
    /* Lists and tuples order the same way — element by element, then by length
     * (py_eq() above already treats tuples as comparable). Only the list case
     * was handled here, so `sorted([(2, "b"), (1, "a")])` compared two tuples,
     * fell through to the -1 at the bottom of this function and stayed in its
     * input order. */
    if ((a->kind == PY_LIST && b->kind == PY_LIST) ||
        (a->kind == PY_TUPLE && b->kind == PY_TUPLE)) {
        uint16_t alen, blen;
        PyObject **ai, **bi;
        if (a->kind == PY_LIST) {
            alen = ((PyList *)a)->len; ai = ((PyList *)a)->items;
            blen = ((PyList *)b)->len; bi = ((PyList *)b)->items;
        } else {
            alen = ((PyTuple *)a)->len; ai = ((PyTuple *)a)->items;
            blen = ((PyTuple *)b)->len; bi = ((PyTuple *)b)->items;
        }
        uint16_t m = alen < blen ? alen : blen;
        for (uint16_t i = 0; i < m; i++) {
            int r = py_cmp(ai[i], bi[i]);
            if (r) return r;
        }
        return (alen < blen) ? -1 : (alen > blen ? 1 : 0);
    }
    return -1;
}

int py_is_instance(PyObject *obj, PyObject *cls) {
    if (!obj || !cls) return 0;
    if (cls->kind == PY_CLASS && obj->kind == PY_INSTANCE) {
        PyInstance *inst = (PyInstance *)obj;
        PyClass *cur = inst->cls;
        PyClass *c = (PyClass *)cls;
        while (cur) {
            if (cur == c) return 1;
            if (cur->base && cur->base->kind == PY_CLASS) {
                cur = (PyClass *)cur->base;
            } else break;
        }
    }
    return 0;
}

/* -------------------------------------------------------------------------
 * Reference counting
 * ------------------------------------------------------------------------- */

void py_inc_ref(PyObject *o) {
    if (o && o->refcnt < 0xFFFF) o->refcnt++;
}

void py_dec_ref(PyObject *o) {
    if (o && o->refcnt > 0) o->refcnt--;
}

/* -------------------------------------------------------------------------
 * String hashing — FNV-1a
 * ------------------------------------------------------------------------- */

uint16_t py_str_hash(const uint8_t *buf, uint16_t len) {
    uint32_t h = 2166136261u;
    const uint8_t *p = buf;
    for (uint16_t i = 0; i < len; i++) {
        h ^= (uint32_t)p[i];
        h *= 16777619u;
    }
    return (uint16_t)((h & 0xFFFF) ^ (h >> 16));
}

/* -------------------------------------------------------------------------
 * List ops
 * ------------------------------------------------------------------------- */

int py_list_append(PyList *list, PyObject *item) {
    if (!list) return -1;
    if (list->len < list->cap) {
        list->items[list->len++] = item;
        return 0;
    }
    /* Grow */
    maybe_collect();
    uint16_t new_cap = list->cap * 2;
    PyObject **new_items = (PyObject **)py_arena_alloc(
                               (uint32_t)new_cap * 8, 8);
    if (!new_items) return -1;
    memcpy(new_items, list->items, (uint64_t)list->len * 8);
    list->items = new_items;
    list->cap   = new_cap;
    list->items[list->len++] = item;
    return 0;
}

PyObject *py_list_get(PyList *list, int64_t idx) {
    if (!list) return 0;
    int64_t n = (int64_t)list->len;
    if (idx < 0) idx += n;
    if (idx < 0 || idx >= n) return 0;
    return list->items[idx];
}

int py_list_set(PyList *list, int64_t idx, PyObject *item) {
    if (!list) return -1;
    int64_t n = (int64_t)list->len;
    if (idx < 0) idx += n;
    if (idx < 0 || idx >= n) return -1;
    list->items[idx] = item;
    return 0;
}

PyObject *py_list_pop(PyList *list) {
    if (!list || list->len == 0) return 0;
    return list->items[--list->len];
}

PyObject *py_list_len(PyList *list) {
    if (!list) return py_int_new(0);
    return py_int_new((int64_t)list->len);
}

/* -------------------------------------------------------------------------
 * Dict ops (open-addressing, linear probing)
 * ------------------------------------------------------------------------- */

/* Stable bucket hash for a dict / set key.
 *
 * Everything except a string used to be hashed by its *pointer*, so two keys
 * that compare equal but are different objects — the same integer written
 * twice, a tuple rebuilt from parts, a float equal to an int — started their
 * probe walk in different buckets. The walk stops at the first empty slot, so
 * the lookup missed even though the key was in the table. Measured:
 * `s = {v % 3 for v in range(10)}` then `0 in s` answered False (len(s) was 3,
 * and `repr` printed {0, 1, 2}); the same test against a three-element literal
 * passed only because the small table had no gap between the two probes. */
static uint64_t dict_mix64(uint64_t v) {
    v ^= v >> 33;
    v *= 0xff51afd7ed558ccdULL;
    v ^= v >> 33;
    v *= 0xc4ceb9fe1a85ec53ULL;
    v ^= v >> 33;
    return v;
}

static uint32_t dict_hash_of(PyObject *key) {
    if (!key) return 0;
    switch (key->kind) {
    case PY_STR:
        return ((PyStr *)key)->hash;
    case PY_INT:
        return (uint32_t)dict_mix64((uint64_t)((PyInt *)key)->value);
    case PY_FLOAT: {
        double d = ((PyFloat *)key)->value;
        /* py_eq treats 1 == 1.0 as equal, so they have to land on the same
         * bucket: an integral float hashes exactly like its integer. */
        int64_t as_i = (int64_t)d;
        if ((double)as_i == d && d < 9.2e18 && d > -9.2e18)
            return (uint32_t)dict_mix64((uint64_t)as_i);
        uint64_t bits = 0;
        memcpy(&bits, &d, sizeof(bits));
        return (uint32_t)dict_mix64(bits);
    }
    case PY_BOOL:
        /* py_eq() says True == 1 and False == 0, so the bucket has to agree:
         * `{True: 'yes', 1: 'one'}` is one entry in Python, and hashing a bool
         * to its own constant put it in a different bucket from the int. */
        return (uint32_t)dict_mix64((uint64_t)(key == PY_TRUE_OBJ ? 1 : 0));
    case PY_NONE:
        return 0x5bd1e995u;
    case PY_TUPLE: {
        PyTuple *t = (PyTuple *)key;
        uint32_t h = 2166136261u;
        for (uint16_t i = 0; i < t->len; i++)
            h = (h ^ dict_hash_of(t->items[i])) * 16777619u;
        return h;
    }
    default:
        /* Objects without a value identity keep pointer hashing: they still
         * compare by identity, so this is consistent with py_eq. */
        return (uint32_t)dict_mix64((uint64_t)(uintptr_t)key);
    }
}

static int32_t dict_find(PyDict *d, PyObject *key) {
    PyObject **slots = PY_DICT_SLOTS(d);
    uint32_t cap = d->cap;
    uint32_t i;

    if (!cap || !slots) return -1;
    i = dict_hash_of(key) % cap;

    for (uint32_t probe = 0; probe < cap; probe++) {
        uint32_t idx = (i + probe) % cap;
        PyObject *k = slots[idx * 2];
        /* A tombstone must not end the walk: keys that were inserted after the
         * deleted one can only be reached by probing past it. */
        if (k == PY_DICT_TOMB) continue;
        if (!k) return -1;
        if (py_eq(k, key)) return (int32_t)idx;
    }
    return -1;
}

/* Store key/val into a slot that is known to be empty or a tombstone, and keep
 * the insertion-order array in step. */
static int dict_insert_at(PyDict *d, uint32_t idx, PyObject *key, PyObject *val) {
    PyObject **slots = PY_DICT_SLOTS(d);
    if (slots[idx * 2] == PY_DICT_TOMB) d->tombs--;
    slots[idx * 2]     = key;
    slots[idx * 2 + 1] = val;
    if (d->order && d->len < d->cap) d->order[d->len] = key;
    d->len++;
    return 0;
}

static void dict_rehash(PyDict *d) {
    uint16_t old_cap = d->cap;
    uint16_t live    = d->len;

    maybe_collect();
    uint16_t new_cap = old_cap ? (uint16_t)(old_cap * 2) : PY_DICT_INIT_CAP;
    PyObject **new_slots = (PyObject **)py_arena_alloc((uint32_t)new_cap * 2 * 8, 8);
    if (!new_slots) return;   /* keep the old table: insertion will report full */
    PyObject **new_order = (PyObject **)py_arena_alloc((uint32_t)new_cap * 8, 8);

    /* Rebuild from the insertion-order array rather than from the bucket array:
     * it visits every live key exactly once and steps over the tombstones that
     * deletes left behind, so a rehash also compacts them away. */
    for (uint16_t n = 0; n < live && n < old_cap; n++) {
        PyObject *k = d->order ? d->order[n] : 0;
        if (!PY_DICT_KEY_LIVE(k)) continue;
        PyObject *v = py_dict_get(d, k);
        uint32_t start = dict_hash_of(k) % new_cap;
        for (uint32_t probe = 0; probe < new_cap; probe++) {
            uint32_t idx = (start + probe) % new_cap;
            if (!new_slots[idx * 2]) {
                new_slots[idx * 2]     = k;
                new_slots[idx * 2 + 1] = v;
                break;
            }
        }
        if (new_order) new_order[n] = k;
    }

    d->slots = new_slots;
    d->cap   = new_cap;
    if (new_order) d->order = new_order;
    d->tombs = 0;
}

PyObject *py_dict_get(PyDict *dict, PyObject *key) {
    if (!dict) return 0;
    int32_t idx = dict_find(dict, key);
    if (idx < 0) return 0;
    return PY_DICT_SLOTS(dict)[idx * 2 + 1];
}

int py_dict_set(PyDict *dict, PyObject *key, PyObject *val) {
    if (!dict || !key) return -1;

    /* Tombstones count toward occupancy: they keep probe chains alive, so the
     * table only stays fast while live + deleted entries fit the load factor. */
    if ((uint32_t)(dict->len + dict->tombs) * 4 > (uint32_t)dict->cap * 3) {
        dict_rehash(dict);
    }

    PyObject **slots = PY_DICT_SLOTS(dict);
    uint32_t cap = dict->cap;
    uint32_t i;

    if (!slots || !cap) return -1;
    i = dict_hash_of(key) % cap;

    int32_t tomb = -1;
    for (uint32_t probe = 0; probe < cap; probe++) {
        uint32_t idx = (i + probe) % cap;
        PyObject *k = slots[idx * 2];
        if (k == PY_DICT_TOMB) {
            if (tomb < 0) tomb = (int32_t)idx;
            continue;
        }
        if (!k) {
            return dict_insert_at(dict, (tomb >= 0) ? (uint32_t)tomb : idx, key, val);
        }
        if (py_eq(k, key)) {
            slots[idx * 2 + 1] = val;
            return 0;
        }
    }
    /* Table has no empty slot left but may still have a reusable tombstone. */
    if (tomb >= 0) return dict_insert_at(dict, (uint32_t)tomb, key, val);
    return -1;
}

int py_dict_has(PyDict *dict, PyObject *key) {
    if (!dict) return 0;
    return dict_find(dict, key) >= 0;
}

int py_dict_del(PyDict *dict, PyObject *key) {
    if (!dict) return -1;
    int32_t idx = dict_find(dict, key);
    if (idx < 0) return -1;
    PyObject **slots = PY_DICT_SLOTS(dict);
    uint16_t before = dict->len;

    slots[idx * 2]     = PY_DICT_TOMB;
    slots[idx * 2 + 1] = 0;
    dict->len--;
    dict->tombs++;

    /* Keep the insertion-order array dense and ordered (a delete is O(n), and
     * these dicts are small; iteration order is what repr and json need). */
    if (dict->order) {
        uint16_t w = 0;
        int dropped = 0;
        for (uint16_t r = 0; r < before && r < dict->cap; r++) {
            PyObject *ok = dict->order[r];
            if (!dropped && PY_DICT_KEY_LIVE(ok) && py_eq(ok, key)) {
                dropped = 1;
                continue;
            }
            dict->order[w++] = ok;
        }
    }

    if ((uint32_t)(dict->len + dict->tombs) * 4 > (uint32_t)dict->cap * 3) {
        dict_rehash(dict);
    }
    return 0;
}

void py_dict_clear(PyDict *dict) {
    if (!dict) return;
    if (dict->slots && dict->cap) {
        for (uint32_t i = 0; i < (uint32_t)dict->cap * 2; i++) dict->slots[i] = 0;
    }
    if (dict->order && dict->cap) {
        for (uint32_t i = 0; i < (uint32_t)dict->cap; i++) dict->order[i] = 0;
    }
    dict->len   = 0;
    dict->tombs = 0;
}

uint16_t py_dict_len(PyDict *dict) {
    return dict ? dict->len : 0;
}

PyObject *py_dict_key_at(PyDict *dict, uint16_t i) {
    if (!dict) return 0;
    if (dict->order) {
        if (i >= dict->len || i >= dict->cap) return 0;
        PyObject *k = dict->order[i];
        return PY_DICT_KEY_LIVE(k) ? k : 0;
    }
    /* No order array (the arena was full when the dict was made): fall back to
     * walking the bucket table so repr/json still see every entry. */
    PyObject **slots = PY_DICT_SLOTS(dict);
    uint16_t seen = 0;
    for (uint32_t b = 0; b < (uint32_t)dict->cap; b++) {
        PyObject *k = slots[b * 2];
        if (!PY_DICT_KEY_LIVE(k)) continue;
        if (seen == i) return k;
        seen++;
    }
    return 0;
}

/* -------------------------------------------------------------------------
 * Attribute access
 * ------------------------------------------------------------------------- */

/* -------------------------------------------------------------------------
 * Builtin methods of the container / str kinds
 *
 * The VM used to have no method table at all: py_get_attr() only knew about
 * instances, classes, modules and functions, so `lst.append(x)` loaded NULL,
 * py_call() saw NULL and evaluated to None. The statement looked like it ran
 * and the mutation was silently dropped. The tables below are the names that
 * resolve to a PyBoundMethod; anything else still returns nothing.
 * ------------------------------------------------------------------------- */

typedef struct {
    const char *name;
    uint8_t     len;
    uint16_t    id;
} BoundMethodName;

static const BoundMethodName list_methods[] = {
    {"append",    6, PYBM_LIST_APPEND},
    {"extend",    6, PYBM_LIST_EXTEND},
    {"insert",    6, PYBM_LIST_INSERT},
    {"pop",       3, PYBM_LIST_POP},
    {"remove",    6, PYBM_LIST_REMOVE},
    {"clear",     5, PYBM_LIST_CLEAR},
    {"index",     5, PYBM_LIST_INDEX},
    {"count",     5, PYBM_LIST_COUNT},
    {"reverse",   7, PYBM_LIST_REVERSE},
    {"copy",      4, PYBM_LIST_COPY},
    {"sort",      4, PYBM_LIST_SORT},
};

static const BoundMethodName dict_methods[] = {
    {"get",       3, PYBM_DICT_GET},
    {"keys",      4, PYBM_DICT_KEYS},
    {"values",    6, PYBM_DICT_VALUES},
    {"items",     5, PYBM_DICT_ITEMS},
    {"pop",       3, PYBM_DICT_POP},
    {"setdefault",10, PYBM_DICT_SETDEFAULT},
    {"update",    6, PYBM_DICT_UPDATE},
    {"clear",     5, PYBM_DICT_CLEAR},
    {"copy",      4, PYBM_DICT_COPY},
};

static const BoundMethodName str_methods[] = {
    {"split",      5, PYBM_STR_SPLIT},
    {"strip",      5, PYBM_STR_STRIP},
    {"lstrip",     6, PYBM_STR_LSTRIP},
    {"rstrip",     6, PYBM_STR_RSTRIP},
    {"upper",      5, PYBM_STR_UPPER},
    {"lower",      5, PYBM_STR_LOWER},
    {"replace",    7, PYBM_STR_REPLACE},
    {"startswith",10, PYBM_STR_STARTSWITH},
    {"endswith",   8, PYBM_STR_ENDSWITH},
    {"join",       4, PYBM_STR_JOIN},
    {"find",       4, PYBM_STR_FIND},
    {"index",      5, PYBM_STR_INDEX},
    {"count",      5, PYBM_STR_COUNT},
    {"isdigit",    7, PYBM_STR_ISDIGIT},
    {"isalpha",    7, PYBM_STR_ISALPHA},
    {"isspace",    7, PYBM_STR_ISSPACE},
    {"title",      5, PYBM_STR_TITLE},
};

static const BoundMethodName set_methods[] = {
    {"add",        3, PYBM_SET_ADD},
    {"discard",    7, PYBM_SET_DISCARD},
    {"remove",     6, PYBM_SET_REMOVE},
    {"clear",      5, PYBM_SET_CLEAR},
    {"copy",       4, PYBM_SET_COPY},
    {"update",     6, PYBM_SET_UPDATE},
};

#define BM_TABLE_LEN(t) ((uint16_t)(sizeof(t) / sizeof((t)[0])))

static uint16_t bound_method_id(uint8_t kind, PyStr *name) {
    const BoundMethodName *tab;
    uint16_t n;
    switch (kind) {
    case PY_LIST: tab = list_methods; n = BM_TABLE_LEN(list_methods); break;
    case PY_DICT: tab = dict_methods; n = BM_TABLE_LEN(dict_methods); break;
    case PY_STR:  tab = str_methods;  n = BM_TABLE_LEN(str_methods);  break;
    case PY_SET:  tab = set_methods;  n = BM_TABLE_LEN(set_methods);  break;
    default: return 0;
    }
    for (uint16_t i = 0; i < n; i++) {
        if (name->len == tab[i].len &&
            memcmp(name->data, tab[i].name, tab[i].len) == 0) {
            return tab[i].id;
        }
    }
    return 0;
}

PyObject *py_get_attr(PyObject *obj, PyStr *name) {
    if (!obj || !name) return 0;

    if (obj->kind == PY_INSTANCE) {
        PyInstance *inst = (PyInstance *)obj;
        PyObject *v = py_dict_get(inst->attrs, (PyObject *)name);
        if (v) return v;
        if (inst->cls) {
            v = py_dict_get(inst->cls->attrs, (PyObject *)name);
            if (v) {
                /* A function living in the class dict is an instance method:
                 * hand back a binding so `p.total()` passes `p` as `self`.
                 * Returning the bare function made the call one argument
                 * short, and the method body read garbage as self. */
                if (v->kind == PY_FUNCTION) return py_bound_method_new_fn(obj, v);
                return v;
            }
            PyObject *base = inst->cls->base;
            while (base && base->kind == PY_CLASS) {
                PyClass *bc = (PyClass *)base;
                v = py_dict_get(bc->attrs, (PyObject *)name);
                if (v) {
                    if (v->kind == PY_FUNCTION) return py_bound_method_new_fn(obj, v);
                    return v;
                }
                base = bc->base;
            }
        }
        return 0;
    }

    if (obj->kind == PY_CLASS) {
        PyClass *c = (PyClass *)obj;
        PyObject *v = py_dict_get(c->attrs, (PyObject *)name);
        if (v) return v;
        PyObject *base = c->base;
        while (base && base->kind == PY_CLASS) {
            PyClass *bc = (PyClass *)base;
            v = py_dict_get(bc->attrs, (PyObject *)name);
            if (v) return v;
            base = bc->base;
        }
        return 0;
    }

    if (obj->kind == PY_MODULE) {
        return py_dict_get(((PyModule *)obj)->globals, (PyObject *)name);
    }

    if (obj->kind == PY_FUNCTION) {
        PyFunction *f = (PyFunction *)obj;
        if (name->len == 6 && memcmp(name->data, "__code", 6) == 0) {
            return f->code;
        }
        if (name->len == 9 && memcmp(name->data, "__globals", 9) == 0) {
            return f->globals;
        }
        if (name->len == 9 && memcmp(name->data, "__closure", 9) == 0) {
            return f->closure;
        }
        return 0;
    }

    /* Container / str methods: `lst.append` is an attribute like any other and
     * has to answer with something callable. */
    if (obj->kind == PY_LIST || obj->kind == PY_DICT ||
        obj->kind == PY_STR  || obj->kind == PY_SET) {
        uint16_t meth = bound_method_id(obj->kind, name);
        if (meth) return py_bound_method_new(obj, meth);
        return 0;
    }

    return 0;
}

int py_set_attr(PyObject *obj, PyStr *name, PyObject *val) {
    if (!obj || !name) return -1;
    if (obj->kind == PY_INSTANCE) {
        return py_dict_set(((PyInstance *)obj)->attrs, (PyObject *)name, val);
    }
    if (obj->kind == PY_CLASS) {
        return py_dict_set(((PyClass *)obj)->attrs, (PyObject *)name, val);
    }
    if (obj->kind == PY_MODULE) {
        return py_dict_set(((PyModule *)obj)->globals, (PyObject *)name, val);
    }
    return -1;
}

/* `del obj.name` has to remove the key, not overwrite its value with NULL: a
 * NULL-valued live slot still occupies the dict, breaks rehash accounting and
 * leaves `obj.name` answering NULL — indistinguishable from "never set". Like
 * CPython, only the object's own dict is searched (a class attribute cannot be
 * deleted through an instance). */
int py_del_attr(PyObject *obj, PyStr *name) {
    if (!obj || !name) return -1;
    PyDict *d = 0;
    if (obj->kind == PY_INSTANCE)      d = ((PyInstance *)obj)->attrs;
    else if (obj->kind == PY_CLASS)    d = ((PyClass *)obj)->attrs;
    else if (obj->kind == PY_MODULE)   d = ((PyModule *)obj)->globals;
    if (!d) return -1;
    if (!py_dict_has(d, (PyObject *)name)) return -1;
    return py_dict_del(d, (PyObject *)name);
}

/* -------------------------------------------------------------------------
 * Subscript
 * ------------------------------------------------------------------------- */

PyObject *py_get_subscr(PyObject *obj, PyObject *key) {
    if (!obj || !key) return 0;

    if (obj->kind == PY_LIST || obj->kind == PY_TUPLE) {
        if (key->kind != PY_INT) return 0;
        int64_t idx = ((PyInt *)key)->value;
        if (obj->kind == PY_LIST) {
            return py_list_get((PyList *)obj, idx);
        }
        PyTuple *t = (PyTuple *)obj;
        int64_t n = (int64_t)t->len;
        if (idx < 0) idx += n;
        if (idx < 0 || idx >= n) return 0;
        return t->items[idx];
    }

    if (obj->kind == PY_DICT) {
        return py_dict_get((PyDict *)obj, key);
    }

    if (obj->kind == PY_STR) {
        if (key->kind != PY_INT) return 0;
        int64_t idx = ((PyInt *)key)->value;
        PyStr *s = (PyStr *)obj;
        int64_t n = s->len;
        if (idx < 0) idx += n;
        if (idx < 0 || idx >= n) return 0;
        return py_str_new(&s->data[idx], 1);
    }

    return 0;
}

int py_set_subscr(PyObject *obj, PyObject *key, PyObject *val) {
    if (!obj || !key) return -1;
    if (obj->kind == PY_LIST) {
        if (key->kind != PY_INT) return -1;
        return py_list_set((PyList *)obj, ((PyInt *)key)->value, val);
    }
    if (obj->kind == PY_DICT) {
        return py_dict_set((PyDict *)obj, key, val);
    }
    return -1;
}

/* `del obj[key]`. This used to be spelled "store NULL at the subscript", so
 * `del d['a']` left the key in place holding a None value and `del l[0]`
 * produced [None, 2, 3] — nothing was ever removed, and len() never moved. */
int py_del_subscr(PyObject *obj, PyObject *key) {
    if (!obj || !key) return -1;

    if (obj->kind == PY_DICT) {
        return py_dict_del((PyDict *)obj, key);
    }

    if (obj->kind == PY_LIST) {
        if (key->kind != PY_INT) return -2;
        PyList *l = (PyList *)obj;
        int64_t idx = ((PyInt *)key)->value;
        int64_t n = (int64_t)l->len;
        if (idx < 0) idx += n;
        if (idx < 0 || idx >= n) return -1;
        for (int64_t i = idx; i + 1 < n; i++) l->items[i] = l->items[i + 1];
        l->len--;
        l->items[l->len] = 0;
        return 0;
    }

    /* str / tuple / set are either immutable or not subscriptable. */
    return -2;
}

/* -------------------------------------------------------------------------
 * Number ops
 * ------------------------------------------------------------------------- */

/* True / False are bare singletons (PY_BOOL carries no value field), and every
 * arithmetic path below only knew PY_INT / PY_FLOAT. So `True + True` fell
 * through to the NULL at the bottom of num_add() and printed as None,
 * `False * 5` was None, `True == 1` was False and `-True` was None. Python
 * treats a bool as the int it stands for, so coerce the operand once here. */
static inline PyObject *num_coerce(PyObject *o) {
    if (o && o->kind == PY_BOOL) return py_int_new(o == PY_TRUE_OBJ ? 1 : 0);
    return o;
}

static inline PyObject *num_add(PyObject *a, PyObject *b) {
    a = num_coerce(a);
    b = num_coerce(b);
    if (!a || !b) return 0;
    if (a->kind == PY_INT && b->kind == PY_INT) {
        return py_int_new(((PyInt *)a)->value + ((PyInt *)b)->value);
    }
    if ((a->kind == PY_INT || a->kind == PY_FLOAT) &&
        (b->kind == PY_INT || b->kind == PY_FLOAT)) {
        double da = (a->kind == PY_INT) ? (double)((PyInt *)a)->value
                                        : ((PyFloat *)a)->value;
        double db = (b->kind == PY_INT) ? (double)((PyInt *)b)->value
                                        : ((PyFloat *)b)->value;
        return py_float_new(da + db);
    }
    return 0;
}

static inline PyObject *num_sub(PyObject *a, PyObject *b) {
    a = num_coerce(a);
    b = num_coerce(b);
    if (!a || !b) return 0;
    if (a->kind == PY_INT && b->kind == PY_INT) {
        return py_int_new(((PyInt *)a)->value - ((PyInt *)b)->value);
    }
    if ((a->kind == PY_INT || a->kind == PY_FLOAT) &&
        (b->kind == PY_INT || b->kind == PY_FLOAT)) {
        double da = (a->kind == PY_INT) ? (double)((PyInt *)a)->value
                                        : ((PyFloat *)a)->value;
        double db = (b->kind == PY_INT) ? (double)((PyInt *)b)->value
                                        : ((PyFloat *)b)->value;
        return py_float_new(da - db);
    }
    return 0;
}

static inline PyObject *num_mul(PyObject *a, PyObject *b) {
    a = num_coerce(a);
    b = num_coerce(b);
    if (!a || !b) return 0;
    if (a->kind == PY_INT && b->kind == PY_INT) {
        return py_int_new(((PyInt *)a)->value * ((PyInt *)b)->value);
    }
    if ((a->kind == PY_INT || a->kind == PY_FLOAT) &&
        (b->kind == PY_INT || b->kind == PY_FLOAT)) {
        double da = (a->kind == PY_INT) ? (double)((PyInt *)a)->value
                                        : ((PyFloat *)a)->value;
        double db = (b->kind == PY_INT) ? (double)((PyInt *)b)->value
                                        : ((PyFloat *)b)->value;
        return py_float_new(da * db);
    }
    return 0;
}

static inline PyObject *num_div(PyObject *a, PyObject *b) {
    a = num_coerce(a);
    b = num_coerce(b);
    if (!a || !b) return 0;
    if (a->kind == PY_INT && b->kind == PY_INT) {
        if (((PyInt *)b)->value == 0) return 0;
        return py_float_new((double)((PyInt *)a)->value /
                            (double)((PyInt *)b)->value);
    }
    if ((a->kind == PY_INT || a->kind == PY_FLOAT) &&
        (b->kind == PY_INT || b->kind == PY_FLOAT)) {
        double db = (b->kind == PY_INT) ? (double)((PyInt *)b)->value
                                        : ((PyFloat *)b)->value;
        if (db == 0.0) return 0;
        double da = (a->kind == PY_INT) ? (double)((PyInt *)a)->value
                                        : ((PyFloat *)a)->value;
        return py_float_new(da / db);
    }
    return 0;
}

static inline PyObject *num_mod(PyObject *a, PyObject *b) {
    a = num_coerce(a);
    b = num_coerce(b);
    if (!a || !b) return 0;
    if (a->kind == PY_INT && b->kind == PY_INT) {
        int64_t vb = ((PyInt *)b)->value;
        if (vb == 0) return 0;
        int64_t r = ((PyInt *)a)->value % vb;
        if (r && ((r < 0) != (vb < 0))) r += vb;
        return py_int_new(r);
    }
    if ((a->kind == PY_INT || a->kind == PY_FLOAT) &&
        (b->kind == PY_INT || b->kind == PY_FLOAT)) {
        double db = (b->kind == PY_INT) ? (double)((PyInt *)b)->value
                                        : ((PyFloat *)b)->value;
        if (db == 0.0) return 0;
        double da = (a->kind == PY_INT) ? (double)((PyInt *)a)->value
                                        : ((PyFloat *)a)->value;
        return py_float_new(py_fmod(da, db));
    }
    return 0;
}

static inline PyObject *num_floordiv(PyObject *a, PyObject *b) {
    a = num_coerce(a);
    b = num_coerce(b);
    if (!a || !b) return 0;
    if (a->kind == PY_INT && b->kind == PY_INT) {
        int64_t vb = ((PyInt *)b)->value;
        if (vb == 0) return 0;
        int64_t r = ((PyInt *)a)->value / vb;
        if ((((PyInt *)a)->value % vb) &&
            ((((PyInt *)a)->value < 0) != (vb < 0))) {
            r--;
        }
        return py_int_new(r);
    }
    if ((a->kind == PY_INT || a->kind == PY_FLOAT) &&
        (b->kind == PY_INT || b->kind == PY_FLOAT)) {
        double db = (b->kind == PY_INT) ? (double)((PyInt *)b)->value
                                        : ((PyFloat *)b)->value;
        if (db == 0.0) return 0;
        double da = (a->kind == PY_INT) ? (double)((PyInt *)a)->value
                                        : ((PyFloat *)a)->value;
        return py_float_new(py_floor(da / db));
    }
    return 0;
}

/* `**` used to run every combination through ipow_impl() (a double), which
 * lost the low digits of big exact powers (3 ** 34 printed ...568), truncated a
 * fractional exponent to an integer (2 ** 0.5 == 1.0), returned 0 for a
 * negative integer exponent (2 ** -1) and produced INT64_MIN for 0 ** -1 (a
 * ZeroDivisionError in CPython) and for anything above int64 (2 ** 100).
 * Integer ** integer now stays in integer arithmetic, negative exponents
 * produce a float like CPython, and the failure cases report a code. */
PyObject *py_pow_err(PyObject *a, PyObject *b, int *err) {
    if (err) *err = PY_NUM_OK;
    if (!a || !b) { if (err) *err = PY_NUM_TYPE; return 0; }
    a = num_coerce(a);
    b = num_coerce(b);
    if (!a || !b) { if (err) *err = PY_NUM_TYPE; return 0; }

    if (a->kind == PY_INT && b->kind == PY_INT) {
        int64_t base = ((PyInt *)a)->value;
        int64_t e = ((PyInt *)b)->value;
        if (e >= 0) {
            int64_t r;
            if (!ipow_i64(base, e, &r)) {
                if (err) *err = PY_NUM_OVERFLOW;
                return 0;
            }
            return py_int_new(r);
        }
        /* Negative exponent: CPython returns a float, so 2 ** -1 is 0.5. */
        if (base == 0) {
            if (err) *err = PY_NUM_ZDIV;
            return 0;
        }
        if (base == 1) return py_float_new(1.0);
        if (base == -1) return py_float_new((e & 1) ? -1.0 : 1.0);
        return py_float_new(py_pow_double((double)base, (double)e, err));
    }

    if ((a->kind == PY_INT || a->kind == PY_FLOAT) &&
        (b->kind == PY_INT || b->kind == PY_FLOAT)) {
        double da = (a->kind == PY_INT) ? (double)((PyInt *)a)->value
                                        : ((PyFloat *)a)->value;
        double db = (b->kind == PY_INT) ? (double)((PyInt *)b)->value
                                        : ((PyFloat *)b)->value;
        double r = py_pow_double(da, db, err);
        if (err && *err) return 0;
        return py_float_new(r);
    }

    if (err) *err = PY_NUM_TYPE;
    return 0;
}

PyObject *py_add(PyObject *a, PyObject *b) {
    if (!a || !b) return 0;

    if (a->kind == PY_LIST && b->kind == PY_LIST) {
        PyList *la = (PyList *)a, *lb = (PyList *)b;
        PyObject *result = py_list_new();
        if (!result) return 0;
        PyList *out = (PyList *)result;
        uint16_t total = la->len + lb->len;
        if (total > out->cap) {
            out->cap = total;
            out->items = (PyObject **)py_arena_alloc(
                (uint32_t)total * 8, 8);
            if (!out->items) return 0;
        }
        for (uint16_t i = 0; i < la->len; i++)
            out->items[out->len++] = la->items[i];
        for (uint16_t i = 0; i < lb->len; i++)
            out->items[out->len++] = lb->items[i];
        return result;
    }

    if (a->kind == PY_STR && b->kind == PY_STR) {
        PyStr *sa = (PyStr *)a, *sb = (PyStr *)b;
        uint16_t total = sa->len + sb->len;
        uint8_t *buf = (uint8_t *)py_arena_alloc(total, 1);
        /* Concat is the first thing that runs out of room in a loop that keeps
         * growing a string; without this guard the memcpy below wrote through
         * NULL once the arena was full. */
        if (!buf) return 0;
        memcpy(buf, sa->data, sa->len);
        memcpy(buf + sa->len, sb->data, sb->len);
        return py_str_new(buf, total);
    }

    if (a->kind == PY_TUPLE && b->kind == PY_TUPLE) {
        /* `(1, 2) + (3,)`. Without this branch num_add() returned NULL, the
         * caller still pushed it, and the expression silently printed None. */
        PyTuple *ta = (PyTuple *)a, *tb = (PyTuple *)b;
        uint16_t total = (uint16_t)(ta->len + tb->len);
        if (total == 0) return py_tuple_new(0, 0);
        PyObject **items = (PyObject **)py_arena_alloc((uint32_t)total * 8, 8);
        if (!items) return 0;
        for (uint16_t i = 0; i < ta->len; i++) items[i] = ta->items[i];
        for (uint16_t i = 0; i < tb->len; i++) items[ta->len + i] = tb->items[i];
        return py_tuple_new(items, total);
    }

    return num_add(a, b);
}

PyObject *py_sub(PyObject *a, PyObject *b) {
    if (!a || !b) return 0;
    return num_sub(a, b);
}

PyObject *py_mul(PyObject *a, PyObject *b) {
    if (!a || !b) return 0;

    /* List * int or int * list */
    if ((a->kind == PY_LIST && b->kind == PY_INT) ||
        (a->kind == PY_INT && b->kind == PY_LIST)) {
        PyList *src = (a->kind == PY_LIST) ? (PyList *)a : (PyList *)b;
        int64_t n = (a->kind == PY_LIST) ? ((PyInt *)b)->value
                                        : ((PyInt *)a)->value;
        PyObject *result = py_list_new();
        if (!result) return 0;
        PyList *out = (PyList *)result;
        int64_t total_len = (int64_t)src->len * n;
        if (total_len < 0) total_len = 0;
        if ((uint32_t)total_len > out->cap) {
            out->cap = (uint16_t)total_len;
            out->items = (PyObject **)py_arena_alloc(
                (uint32_t)out->cap * 8, 8);
            if (!out->items) return 0;
        }
        for (int64_t i = 0; i < n; i++)
            for (uint16_t j = 0; j < src->len; j++)
                out->items[out->len++] = src->items[j];
        return result;
    }

    /* Tuple repetition, the tuple counterpart of the list branch above:
     * `(0,) * 3` used to fall through to num_mul() and come back NULL, which
     * printed as None. */
    if ((a->kind == PY_TUPLE && b->kind == PY_INT) ||
        (a->kind == PY_INT && b->kind == PY_TUPLE)) {
        PyTuple *src = (a->kind == PY_TUPLE) ? (PyTuple *)a : (PyTuple *)b;
        int64_t n = (a->kind == PY_TUPLE) ? ((PyInt *)b)->value
                                         : ((PyInt *)a)->value;
        if (n <= 0 || src->len == 0) return py_tuple_new(0, 0);
        int64_t total = (int64_t)src->len * n;
        if (total > 0xFFFF) total = 0xFFFF;
        PyObject **items = (PyObject **)py_arena_alloc((uint32_t)total * 8, 8);
        if (!items) return 0;
        uint16_t w = 0;
        for (int64_t i = 0; i < n && w < (uint16_t)total; i++)
            for (uint16_t j = 0; j < src->len && w < (uint16_t)total; j++)
                items[w++] = src->items[j];
        return py_tuple_new(items, w);
    }

    /* Str * int */
    if ((a->kind == PY_STR && b->kind == PY_INT) ||
        (a->kind == PY_INT && b->kind == PY_STR)) {
        PyStr *src = (a->kind == PY_STR) ? (PyStr *)a : (PyStr *)b;
        int64_t n = (a->kind == PY_STR) ? ((PyInt *)b)->value
                                        : ((PyInt *)a)->value;
        if (n <= 0) return py_str_new(0, 0);
        uint32_t total = (uint32_t)src->len * (uint32_t)n;
        uint8_t *buf = (uint8_t *)py_arena_alloc(total, 1);
        if (!buf) return 0;   /* arena exhausted */
        for (int64_t i = 0; i < n; i++) {
            memcpy(buf + (uint32_t)i * src->len, src->data, src->len);
        }
        return py_str_new(buf, (uint16_t)total);
    }

    return num_mul(a, b);
}

PyObject *py_div(PyObject *a, PyObject *b) {
    if (!a || !b) return 0;
    return num_div(a, b);
}

PyObject *py_mod(PyObject *a, PyObject *b) {
    if (!a || !b) return 0;
    return num_mod(a, b);
}

PyObject *py_floordiv(PyObject *a, PyObject *b) {
    if (!a || !b) return 0;
    return num_floordiv(a, b);
}

PyObject *py_pow(PyObject *a, PyObject *b) {
    int err = PY_NUM_OK;
    return py_pow_err(a, b, &err);
}

/* `<<` and `>>`. The VM used to shift the raw int64 (`(int64_t)a << b`), which
 * is undefined behaviour for a negative or >= 64 count: on x86-64 the count is
 * masked, so `1 << -1` silently produced INT64_MIN and `1 << 64` produced 1.
 * Non-integer operands fell into a `else vm_push(py_int_new(0))` and printed 0.
 * CPython says ValueError / (a big int, i.e. OverflowError here, no bignum) /
 * TypeError respectively. */
PyObject *py_shift(PyObject *a, PyObject *b, int left, int *err) {
    if (err) *err = PY_NUM_OK;
    a = num_coerce(a);
    b = num_coerce(b);
    if (!a || !b || a->kind != PY_INT || b->kind != PY_INT) {
        if (err) *err = PY_NUM_TYPE;
        return 0;
    }
    int64_t v = ((PyInt *)a)->value;
    int64_t n = ((PyInt *)b)->value;
    if (n < 0) {                       /* ValueError: negative shift count */
        if (err) *err = PY_NUM_VALUE;
        return 0;
    }
    if (n >= 64) {                     /* would need a bignum */
        if (left) {
            if (v != 0) {
                if (err) *err = PY_NUM_OVERFLOW;
                return 0;
            }
            return py_int_new(0);      /* 0 << n is still 0 */
        }
        return py_int_new(v < 0 ? -1 : 0);   /* a right shift fills with sign */
    }
    if (left) {
        int64_t r;
        if (!mul_i64(v, (int64_t)1 << n, &r)) {
            if (err) *err = PY_NUM_OVERFLOW;
            return 0;
        }
        return py_int_new(r);
    }
    return py_int_new(v >> n);
}

PyObject *py_neg(PyObject *a) {
    if (!a) return 0;
    a = num_coerce(a);
    if (!a) return 0;
    if (a->kind == PY_INT)  return py_int_new(-((PyInt *)a)->value);
    if (a->kind == PY_FLOAT) return py_float_new(-((PyFloat *)a)->value);
    return 0;
}

PyObject *py_pos(PyObject *a) {
    if (!a) return 0;
    a = num_coerce(a);
    if (!a) return 0;
    if (a->kind == PY_INT)  return py_int_new(((PyInt *)a)->value);
    if (a->kind == PY_FLOAT) return py_float_new(((PyFloat *)a)->value);
    return 0;
}

PyObject *py_invert(PyObject *a) {
    if (!a) return 0;
    a = num_coerce(a);
    if (!a) return 0;
    if (a->kind == PY_INT)  return py_int_new(~((PyInt *)a)->value);
    return 0;
}

/* -------------------------------------------------------------------------
 * Iteration helpers
 * ------------------------------------------------------------------------- */

int py_len(PyObject *o, int64_t *out) {
    if (!o || !out) return -1;
    switch (o->kind) {
    case PY_STR:    *out = ((PyStr *)o)->len;         return 0;
    case PY_LIST:   *out = ((PyList *)o)->len;        return 0;
    case PY_TUPLE:  *out = ((PyTuple *)o)->len;       return 0;
    case PY_DICT:
    case PY_SET:    *out = ((PyDict *)o)->len;        return 0;
    default:        return -1;
    }
}

int py_contains(PyObject *container, PyObject *item) {
    if (!container) return 0;

    if (container->kind == PY_LIST) {
        PyList *l = (PyList *)container;
        for (uint16_t i = 0; i < l->len; i++)
            if (py_eq(l->items[i], item)) return 1;
        return 0;
    }

    if (container->kind == PY_TUPLE) {
        PyTuple *t = (PyTuple *)container;
        for (uint16_t i = 0; i < t->len; i++)
            if (py_eq(t->items[i], item)) return 1;
        return 0;
    }

    if (container->kind == PY_DICT || container->kind == PY_SET) {
        return py_dict_has((PyDict *)container, item);
    }

    if (container->kind == PY_STR && item->kind == PY_STR) {
        PyStr *hay = (PyStr *)container;
        PyStr *needle = (PyStr *)item;
        if (needle->len == 0) return 1;
        if (needle->len > hay->len) return 0;
        for (uint16_t i = 0; i + needle->len <= hay->len; i++) {
            if (memcmp(hay->data + i, needle->data, needle->len) == 0)
                return 1;
        }
        return 0;
    }

    return 0;
}
