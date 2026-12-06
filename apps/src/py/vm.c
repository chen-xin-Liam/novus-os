/**
 * nus-python - Bytecode interpreter main loop (~400 lines).
 *
 * Compiles with:
 *   x86_64-w64-mingw32-gcc -ffreestanding -fno-builtin -nostdlib \
 *     -fno-stack-protector -fno-pic -mno-red-zone \
 *     -Isrc/py -I../kernel -I../arch/x86_64/include \
 *     -c src/py/vm.c -o vm.o
 *
 * Provides py_vm_init / py_vm_clear / py_vm_exec / py_vm_eval plus the
 * built-in function table invoked by OP_CALL_FUNCTION.
 */

#include "py.h"

/* -------------------------------------------------------------------------
 * Forward declarations for helpers used in more than one place
 * ------------------------------------------------------------------------- */

static PyObject *py_call(PyObject *func, PyObject **args, uint16_t nargs);
static int32_t   py_vm_run_frame(PyFrame *f);

/* Return-value bridge between OP_RETURN_VALUE and py_call.
 * OP_RETURN_VALUE stores the inner frame's return value here;
 * py_call reads it back after py_vm_run_frame returns. */
static PyObject *g_call_result = 0;

/* -------------------------------------------------------------------------
 * sys_time() / sys_sleep_ms() — freestanding syscall bridges
 * Needed by time_impl.c. These use the kernel's localtime (#69) and
 * sleep_ticks (#38) syscalls through inline asm, matching sys.rs.
 * ------------------------------------------------------------------------- */

#define NV_SYS_SLEEP_TICKS 38u
#define NV_SYS_LOCALTIME   69u

static volatile int64_t nv_sys_sleep_ticks(int64_t ticks) {
    register uint64_t rax __asm__("rax") = NV_SYS_SLEEP_TICKS;
    register uint64_t rdi __asm__("rdi") = (uint64_t)ticks;
    register uint64_t rsi __asm__("rsi") = 0;
    register uint64_t rdx __asm__("rdx") = 0;
    register uint64_t r10 __asm__("r10") = 0;
    __asm__ volatile(
        "syscall"
        : "+r"(rax)
        : "r"(rdi), "r"(rsi), "r"(rdx), "r"(r10)
        : "rcx", "r11", "memory"
    );
    return (int64_t)rax;
}

static volatile int64_t nv_sys_localtime_raw(void) {
    register uint64_t rax __asm__("rax") = NV_SYS_LOCALTIME;
    uint8_t  tmp[16] = {0};
    register uint64_t rdi __asm__("rdi") = (uint64_t)(uintptr_t)tmp;
    register uint64_t rsi __asm__("rsi") = 8;
    register uint64_t rdx __asm__("rdx") = 0;
    register uint64_t r10 __asm__("r10") = 0;
    __asm__ volatile(
        "syscall"
        : "+r"(rax)
        : "r"(rdi), "r"(rsi), "r"(rdx), "r"(r10)
        : "rcx", "r11", "memory"
    );
    /* tmp[0..1] = year hi/lo, tmp[2] = mon, tmp[3] = day, tmp[4] = hour,
     * tmp[5] = min, tmp[6] = sec. Assemble a crude epoch estimate. */
    int year = ((int)tmp[1]) | (((int)tmp[0]) << 8);
    int mon  = tmp[2];
    int day  = tmp[3];
    int hh   = tmp[4];
    int mm   = tmp[5];
    int ss   = tmp[6];
    if (year < 1970) year = 1970;
    int64_t days = 0;
    for (int y = 1970; y < year; y++) {
        int leap = ((y % 4 == 0) && (y % 100 != 0)) || (y % 400 == 0);
        days += leap ? 366 : 365;
    }
    static const int mdays[12] = {31,28,31,30,31,30,31,31,30,31,30,31};
    int leap = ((year % 4 == 0) && (year % 100 != 0)) || (year % 400 == 0);
    for (int m = 1; m < mon; m++) {
        int md = mdays[m - 1];
        if (m == 2 && leap) md = 29;
        days += md;
    }
    days += day - 1;
    int64_t secs = days * 86400LL + hh * 3600 + mm * 60 + ss;
    return secs;
}

/* Exported as sys_time / sys_sleep_ms so time_impl.c can link against them. */
double sys_time(void) {
    return (double)nv_sys_localtime_raw();
}

void sys_sleep_ms(uint64_t ms) {
    if (ms == 0) return;
    /* 1 tick = 10 ms; round up */
    int64_t ticks = (int64_t)((ms + 9) / 10);
    if (ticks < 1) ticks = 1;
    if (ticks > 0x7FFFFFFF) ticks = 0x7FFFFFFF;
    nv_sys_sleep_ticks(ticks);
}

/* tiny string length — no libc */
static inline uint16_t str_len(const char *s) {
    uint16_t n = 0;
    while (s[n]) n++;
    return n;
}

/* -------------------------------------------------------------------------
 * Inline syscall wrapper — the VM needs one freestanding print primitive
 * (for bi_print). SYS_CONSOLE (op 27, fn=0) writes raw bytes to COM1
 * without the kernel-log prefix that SYS_WRITE appends.
 * ------------------------------------------------------------------------- */

#define NV_SYS_CONSOLE 27u

static int64_t nv_sys_console_write(const uint8_t *buf, uint64_t len) {
    /* x86_64 syscall ABI: rax=nr, rdi=a, rsi=b, rdx=c, r10=d */
    register uint64_t rax __asm__("rax") = NV_SYS_CONSOLE;
    register uint64_t rdi __asm__("rdi") = 0;           /* fn=0 → write */
    register uint64_t rsi __asm__("rsi") = (uint64_t)(uintptr_t)buf;
    register uint64_t rdx __asm__("rdx") = len;
    register uint64_t r10 __asm__("r10") = 0;
    __asm__ volatile(
        "syscall"
        : "+r"(rax)
        : "r"(rdi), "r"(rsi), "r"(rdx), "r"(r10)
        : "rcx", "r11", "memory"
    );
    return (int64_t)rax;
}

/* -------------------------------------------------------------------------
 * PyCode layout helpers — PyCode is followed by bytecode, then consts[],
 * names[], varnames[] (all PyObject* arrays). See py.h.
 * ------------------------------------------------------------------------- */

static inline uint8_t *code_get_bc(PyCode *code) {
    return (uint8_t *)(code + 1);
}

static inline PyObject **code_get_consts(PyCode *code) {
    return (PyObject **)(code_get_bc(code) + code->bc_len);
}

static inline PyObject **code_get_names(PyCode *code) {
    return code_get_consts(code) + code->nconsts;
}

static inline PyObject **code_get_varnames(PyCode *code) {
    return code_get_names(code) + code->nnames;
}

/* -------------------------------------------------------------------------
 * Frame stack (up to PY_FRAME_DEPTH nested calls) and global state
 * ------------------------------------------------------------------------- */

static PyFrame  g_frames[PY_FRAME_DEPTH];
static uint8_t  g_frame_top;       /* index of currently executing frame + 1 */
static PyObject *g_last_exception;  /* most recent exception, or NULL */
static PyObject *g_default_globals;
static PyObject *g_default_builtins;

/* -------------------------------------------------------------------------
 * Frame creation, push / pop on the operand stack
 * ------------------------------------------------------------------------- */

static PyFrame *vm_make_frame(PyCode *code, PyObject *globals, PyObject *builtins) {
    if (g_frame_top >= PY_FRAME_DEPTH) {
        /* stack overflow — set exception and return NULL */
        g_last_exception = py_exception_new(
            (PyClass *)py_dict_get(
                (PyDict *)builtins,
                (PyObject *)py_str_new((const uint8_t *)"RuntimeError", 12)),
            py_tuple_new(NULL, 0));
        return NULL;
    }
    PyFrame *f = &g_frames[g_frame_top++];
    /* locals[] already zeroed by BSS — but arena reset can't touch BSS,
     * so explicitly clear to be safe */
    for (int i = 0; i < PY_LOCAL_SIZE; i++) f->locals[i] = 0;
    f->globals  = globals;
    f->builtins = builtins;
    f->code     = code;
    f->ip       = code_get_bc(code);
    f->sp       = 0;
    f->nexti    = 0;
    f->exc      = 0;
    return f;
}

static void vm_push(PyFrame *f, PyObject *o) {
    if (f->sp >= PY_STACK_SIZE) {
        f->exc = py_exception_new(
            (PyClass *)py_dict_get(
                (PyDict *)f->builtins,
                (PyObject *)py_str_new((const uint8_t *)"RuntimeError", 12)),
            py_tuple_new(NULL, 0));
        return;
    }
    f->stack[f->sp++] = o;
}

static PyObject *vm_pop(PyFrame *f) {
    if (f->sp == 0) return 0;
    return f->stack[--f->sp];
}

/* -------------------------------------------------------------------------
 * Built-in functions (C implementations)
 * ------------------------------------------------------------------------- */

/* Forward declaration of PyBuiltinFn signature matching py.h */

static PyObject *bi_print(PyObject *args, uint16_t nargs) {
    (void)nargs;
    /* Concatenate all stringified args with single spaces */
    for (uint16_t i = 0; i < nargs; i++) {
        if (i > 0) nv_sys_console_write((const uint8_t *)" ", 1);
        PyObject *a = ((PyObject **)args)[i];  /* args is actually array-of-PyObject*, see call site */
        if (!a) continue;
        if (a->kind == PY_STR) {
            PyStr *s = (PyStr *)a;
            nv_sys_console_write(s->data, s->len);
        } else {
            /* best-effort: print kind byte + "?" */
            uint8_t buf[16];
            buf[0] = '?';
            buf[1] = 0;
            nv_sys_console_write(buf, 1);
        }
    }
    nv_sys_console_write((const uint8_t *)"\n", 1);
    return py_none();
}

static PyObject *bi_len(PyObject *args, uint16_t nargs) {
    (void)nargs;
    PyObject *a = ((PyObject **)args)[0];
    int64_t out = 0;
    if (a && py_len(a, &out) == 0) return py_int_new(out);
    return py_int_new(0);
}

static PyObject *bi_int(PyObject *args, uint16_t nargs) {
    (void)nargs;
    PyObject *a = ((PyObject **)args)[0];
    if (!a) return py_int_new(0);
    if (a->kind == PY_INT) return a;
    if (a->kind == PY_FLOAT) return py_int_new((int64_t)((PyFloat *)a)->value);
    if (a->kind == PY_BOOL)  return py_int_new(a == PY_TRUE_OBJ ? 1 : 0);
    if (a->kind == PY_STR) {
        /* very lenient parse */
        PyStr *s = (PyStr *)a;
        int64_t v = 0; int neg = 0;
        uint16_t i = 0;
        if (s->data[0] == '-') { neg = 1; i++; }
        for (; i < s->len; i++) {
            if (s->data[i] >= '0' && s->data[i] <= '9')
                v = v * 10 + (s->data[i] - '0');
            else break;
        }
        return py_int_new(neg ? -v : v);
    }
    return py_int_new(0);
}

static PyObject *bi_float(PyObject *args, uint16_t nargs) {
    (void)nargs;
    PyObject *a = ((PyObject **)args)[0];
    if (!a) return py_float_new(0.0);
    if (a->kind == PY_INT)  return py_float_new((double)((PyInt *)a)->value);
    if (a->kind == PY_BOOL) return py_float_new(a == PY_TRUE_OBJ ? 1.0 : 0.0);
    return py_float_new(0.0);
}

static PyObject *bi_bool(PyObject *args, uint16_t nargs) {
    (void)nargs;
    PyObject *a = ((PyObject **)args)[0];
    return py_bool_new(py_is_truthy(a));
}

static PyObject *bi_str(PyObject *args, uint16_t nargs) {
    (void)nargs;
    PyObject *a = ((PyObject **)args)[0];
    if (!a) return py_str_new((const uint8_t *)"None", 4);
    if (a->kind == PY_STR) return a;
    if (a->kind == PY_BOOL) {
        if (a == PY_TRUE_OBJ)  return py_str_new((const uint8_t *)"True", 4);
        if (a == PY_FALSE_OBJ) return py_str_new((const uint8_t *)"False", 5);
    }
    if (a->kind == PY_INT) {
        char tmp[24];
        int64_t v = ((PyInt *)a)->value;
        int n = 0; int neg = 0;
        if (v < 0) { neg = 1; v = -v; }
        if (v == 0) { tmp[n++] = '0'; }
        while (v > 0) { tmp[n++] = '0' + (int)(v % 10); v /= 10; }
        if (neg) tmp[n++] = '-';
        /* reverse */
        for (int i = 0, j = n - 1; i < j; i++, j--) {
            char t = tmp[i]; tmp[i] = tmp[j]; tmp[j] = t;
        }
        return py_str_new((const uint8_t *)tmp, (uint16_t)n);
    }
    return py_str_new((const uint8_t *)"?", 1);
}

static PyObject *bi_list(PyObject *args, uint16_t nargs) {
    PyList *l = (PyList *)py_list_new();
    if (nargs > 0 && args) {
        PyObject *a = ((PyObject **)args)[0];
        if (a && a->kind == PY_LIST) {
            PyList *src = (PyList *)a;
            for (uint16_t i = 0; i < src->len; i++)
                py_list_append(l, src->items[i]);
        } else if (a && a->kind == PY_TUPLE) {
            PyTuple *src = (PyTuple *)a;
            for (uint16_t i = 0; i < src->len; i++)
                py_list_append(l, src->items[i]);
        }
    }
    return (PyObject *)l;
}

static PyObject *bi_tuple(PyObject *args, uint16_t nargs) {
    if (nargs > 0 && args) {
        PyObject *a = ((PyObject **)args)[0];
        if (a && a->kind == PY_LIST) {
            PyList *src = (PyList *)a;
            return py_tuple_new(src->items, src->len);
        }
        if (a && a->kind == PY_TUPLE) return a;
    }
    return py_tuple_new(NULL, 0);
}

static PyObject *bi_dict(PyObject *args, uint16_t nargs) {
    (void)nargs;
    return py_dict_new();
}

static PyObject *bi_set(PyObject *args, uint16_t nargs) {
    (void)nargs;
    return py_set_new();
}

static PyObject *bi_range(PyObject *args, uint16_t nargs) {
    /* Simplified: return tuple(range) since we have no range object */
    int64_t start = 0, stop = 0, step = 1;
    if (nargs >= 1) {
        PyObject *a0 = ((PyObject **)args)[0];
        if (a0 && a0->kind == PY_INT) stop = ((PyInt *)a0)->value;
    }
    if (nargs >= 2) {
        PyObject *a1 = ((PyObject **)args)[1];
        PyObject *a0 = ((PyObject **)args)[0];
        if (a0 && a0->kind == PY_INT) start = ((PyInt *)a0)->value;
        if (a1 && a1->kind == PY_INT) stop  = ((PyInt *)a1)->value;
    }
    if (nargs >= 3) {
        PyObject *a2 = ((PyObject **)args)[2];
        if (a2 && a2->kind == PY_INT) step = ((PyInt *)a2)->value;
    }
    if (step == 0) step = 1;
    /* Count elements, bounded */
    int64_t count = 0;
    if (step > 0) {
        if (stop > start) count = (stop - start - 1) / step + 1;
    } else {
        if (stop < start) count = (start - stop - 1) / (-step) + 1;
    }
    if (count > 4096) count = 4096; /* safety */
    PyObject **items = (PyObject **)py_arena_alloc((uint32_t)(count * sizeof(PyObject *)), 8);
    for (int64_t i = 0; i < count; i++) {
        items[i] = py_int_new(start + i * step);
    }
    return py_tuple_new(items, (uint16_t)count);
}

static PyObject *bi_abs(PyObject *args, uint16_t nargs) {
    (void)nargs;
    PyObject *a = ((PyObject **)args)[0];
    if (a && a->kind == PY_INT) {
        int64_t v = ((PyInt *)a)->value;
        return py_int_new(v < 0 ? -v : v);
    }
    if (a && a->kind == PY_FLOAT) {
        double v = ((PyFloat *)a)->value;
        return py_float_new(v < 0 ? -v : v);
    }
    return a;
}

static PyObject *bi_max(PyObject *args, uint16_t nargs) {
    if (nargs == 0) return py_none();
    PyObject *best = ((PyObject **)args)[0];
    for (uint16_t i = 1; i < nargs; i++) {
        PyObject *cand = ((PyObject **)args)[i];
        if (py_cmp(best, cand) < 0) best = cand;
    }
    return best;
}

static PyObject *bi_min(PyObject *args, uint16_t nargs) {
    if (nargs == 0) return py_none();
    PyObject *best = ((PyObject **)args)[0];
    for (uint16_t i = 1; i < nargs; i++) {
        PyObject *cand = ((PyObject **)args)[i];
        if (py_cmp(best, cand) > 0) best = cand;
    }
    return best;
}

static PyObject *bi_sum(PyObject *args, uint16_t nargs) {
    (void)nargs;
    PyObject *iter = ((PyObject **)args)[0];
    if (!iter) return py_int_new(0);
    int64_t s = 0;
    if (iter->kind == PY_LIST) {
        PyList *l = (PyList *)iter;
        for (uint16_t i = 0; i < l->len; i++) {
            if (l->items[i] && l->items[i]->kind == PY_INT)
                s += ((PyInt *)l->items[i])->value;
        }
    } else if (iter->kind == PY_TUPLE) {
        PyTuple *t = (PyTuple *)iter;
        for (uint16_t i = 0; i < t->len; i++) {
            if (t->items[i] && t->items[i]->kind == PY_INT)
                s += ((PyInt *)t->items[i])->value;
        }
    }
    return py_int_new(s);
}

static PyObject *bi_round(PyObject *args, uint16_t nargs) {
    (void)nargs;
    PyObject *a = ((PyObject **)args)[0];
    if (a && a->kind == PY_FLOAT) {
        double v = ((PyFloat *)a)->value;
        int64_t r = (int64_t)(v < 0 ? v - 0.5 : v + 0.5);
        return py_int_new(r);
    }
    return a;
}

static PyObject *bi_type(PyObject *args, uint16_t nargs) {
    (void)nargs;
    PyObject *a = ((PyObject **)args)[0];
    /* Return a string "int"/"list"/... */
    if (!a) return py_str_new((const uint8_t *)"NoneType", 8);
    switch (a->kind) {
        case PY_NONE:    return py_str_new((const uint8_t *)"NoneType", 8);
        case PY_BOOL:    return py_str_new((const uint8_t *)"bool", 4);
        case PY_INT:     return py_str_new((const uint8_t *)"int", 3);
        case PY_FLOAT:   return py_str_new((const uint8_t *)"float", 5);
        case PY_STR:     return py_str_new((const uint8_t *)"str", 3);
        case PY_LIST:    return py_str_new((const uint8_t *)"list", 4);
        case PY_TUPLE:   return py_str_new((const uint8_t *)"tuple", 5);
        case PY_DICT:    return py_str_new((const uint8_t *)"dict", 4);
        case PY_SET:     return py_str_new((const uint8_t *)"set", 3);
        case PY_FUNCTION: return py_str_new((const uint8_t *)"function", 8);
        case PY_CLASS:   return py_str_new((const uint8_t *)"type", 4);
        case PY_INSTANCE: return py_str_new((const uint8_t *)"instance", 8);
        case PY_MODULE:  return py_str_new((const uint8_t *)"module", 6);
        case PY_EXCEPTION: return py_str_new((const uint8_t *)"Exception", 9);
        case PY_CODE:    return py_str_new((const uint8_t *)"code", 4);
        case PY_BUILTIN_FN: return py_str_new((const uint8_t *)"builtin_function_or_method", 25);
    }
    return py_str_new((const uint8_t *)"?", 1);
}

static PyObject *bi_isinstance(PyObject *args, uint16_t nargs) {
    if (nargs < 2) return py_false();
    PyObject *obj = ((PyObject **)args)[0];
    PyObject *cls = ((PyObject **)args)[1];
    if (py_is_instance(obj, cls)) return py_true();
    return py_false();
}

static PyObject *bi_id(PyObject *args, uint16_t nargs) {
    (void)nargs;
    return py_int_new((int64_t)(uintptr_t)((PyObject **)args)[0]);
}

static PyObject *bi_hash(PyObject *args, uint16_t nargs) {
    (void)nargs;
    PyObject *a = ((PyObject **)args)[0];
    if (a && a->kind == PY_STR) return py_int_new(((PyStr *)a)->hash);
    if (a && a->kind == PY_INT) return py_int_new(((PyInt *)a)->value);
    return py_int_new(0);
}

static PyObject *bi_ord(PyObject *args, uint16_t nargs) {
    (void)nargs;
    PyObject *a = ((PyObject **)args)[0];
    if (a && a->kind == PY_STR && ((PyStr *)a)->len >= 1)
        return py_int_new(((PyStr *)a)->data[0]);
    return py_int_new(0);
}

static PyObject *bi_chr(PyObject *args, uint16_t nargs) {
    (void)nargs;
    PyObject *a = ((PyObject **)args)[0];
    if (a && a->kind == PY_INT) {
        uint8_t b = (uint8_t)((PyInt *)a)->value;
        return py_str_new(&b, 1);
    }
    return py_str_new((const uint8_t *)"", 0);
}

static PyObject *bi_repr(PyObject *args, uint16_t nargs) {
    (void)nargs;
    return bi_str(args, 1); /* same as str() for now */
}

static PyObject *bi_input(PyObject *args, uint16_t nargs) {
    (void)nargs;
    return py_str_new((const uint8_t *)"", 0); /* no input support */
}

/* Sentinel table used by py_call to resolve builtins by name */
typedef struct {
    const char *name;
    PyBuiltinFn fn;
} BuiltinEntry;

static BuiltinEntry builtin_table[] = {
    {"print",     bi_print},
    {"len",       bi_len},
    {"range",     bi_range},
    {"int",       bi_int},
    {"float",     bi_float},
    {"str",       bi_str},
    {"bool",      bi_bool},
    {"list",      bi_list},
    {"tuple",     bi_tuple},
    {"dict",      bi_dict},
    {"set",       bi_set},
    {"max",       bi_max},
    {"min",       bi_min},
    {"abs",       bi_abs},
    {"sum",       bi_sum},
    {"round",     bi_round},
    {"type",      bi_type},
    {"isinstance",bi_isinstance},
    {"id",        bi_id},
    {"hash",      bi_hash},
    {"ord",       bi_ord},
    {"chr",       bi_chr},
    {"repr",      bi_repr},
    {"input",     bi_input},
    {0, 0}
};

/* -------------------------------------------------------------------------
 * py_call — dispatch to PyBuiltin (C function) or PyFunction (new frame)
 * ------------------------------------------------------------------------- */

static PyObject *py_call(PyObject *func, PyObject **args, uint16_t nargs) {
    if (!func) return py_none();

    if (func->kind == PY_BUILTIN_FN) {
        PyBuiltin *b = (PyBuiltin *)func;
        if (b->fn) return b->fn((PyObject *)args, nargs);
        return py_none();
    }

    if (func->kind == PY_FUNCTION) {
        PyFunction *fn = (PyFunction *)func;
        PyFrame *f = vm_make_frame((PyCode *)fn->code, fn->globals, g_default_builtins);
        if (!f) return 0;
        /* Copy args into locals (varnames[0..nargs-1] are the params) */
        for (uint16_t i = 0; i < nargs && i < PY_LOCAL_SIZE; i++) {
            f->locals[i] = args[i];
        }
        /* Execute until the frame finishes or throws */
        g_call_result = 0;
        (void)py_vm_run_frame(f);
        /* Pop frame */
        g_frame_top--;
        if (f->exc) { g_last_exception = f->exc; g_call_result = 0; return 0; }
        PyObject *ret = g_call_result ? g_call_result : py_none();
        g_call_result = 0;
        return ret;
    }

    /* Call an instance / class: __call__ attribute */
    PyStr *call_name = (PyStr *)py_str_new((const uint8_t *)"__call__", 8);
    PyObject *meth = py_get_attr(func, call_name);
    if (meth) return py_call(meth, args, nargs);

    return py_none();
}

/* -------------------------------------------------------------------------
 * Main interpreter loop — operates on a single PyFrame
 * ------------------------------------------------------------------------- */

static int32_t py_vm_run_frame(PyFrame *f) {
    while (1) {
        uint8_t op = *f->ip++;
        uint16_t arg = (uint16_t)f->ip[0] | ((uint16_t)f->ip[1] << 8);
        f->ip += 2;
        f->nexti = (uint16_t)(f->ip - code_get_bc(f->code));

        switch (op) {

        case OP_LOAD_CONST: {
            PyObject *v = code_get_consts(f->code)[arg];
            vm_push(f, v);
            break;
        }
        case OP_LOAD_NAME: {
            /* locals → globals → builtins */
            PyStr *name = (PyStr *)code_get_names(f->code)[arg];
            PyObject *v = py_dict_get((PyDict *)f->globals, (PyObject *)name);
            if (!v) v = py_dict_get((PyDict *)f->builtins, (PyObject *)name);
            vm_push(f, v);
            break;
        }
        case OP_STORE_NAME: {
            PyStr *name = (PyStr *)code_get_names(f->code)[arg];
            PyObject *v = vm_pop(f);
            py_dict_set((PyDict *)f->globals, (PyObject *)name, v);
            break;
        }
        case OP_DELETE_NAME: {
            PyStr *name = (PyStr *)code_get_names(f->code)[arg];
            py_dict_del((PyDict *)f->globals, (PyObject *)name);
            break;
        }

        case OP_LOAD_FAST:    vm_push(f, f->locals[arg]); break;
        case OP_STORE_FAST:   f->locals[arg] = vm_pop(f); break;
        case OP_DELETE_FAST:  f->locals[arg] = 0; break;

        case OP_LOAD_GLOBAL: {
            PyStr *name = (PyStr *)code_get_names(f->code)[arg];
            PyObject *v = py_dict_get((PyDict *)f->builtins, (PyObject *)name);
            if (!v) v = py_dict_get((PyDict *)f->globals, (PyObject *)name);
            vm_push(f, v);
            break;
        }
        case OP_STORE_GLOBAL: {
            PyStr *name = (PyStr *)code_get_names(f->code)[arg];
            PyObject *v = vm_pop(f);
            py_dict_set((PyDict *)f->globals, (PyObject *)name, v);
            break;
        }
        case OP_DELETE_GLOBAL: {
            PyStr *name = (PyStr *)code_get_names(f->code)[arg];
            py_dict_del((PyDict *)f->globals, (PyObject *)name);
            break;
        }

        case OP_LOAD_ATTR: {
            PyObject *o = vm_pop(f);
            PyStr *name = (PyStr *)code_get_names(f->code)[arg];
            vm_push(f, py_get_attr(o, name));
            break;
        }
        case OP_STORE_ATTR: {
            PyObject *v = vm_pop(f);
            PyObject *o = vm_pop(f);
            PyStr *name = (PyStr *)code_get_names(f->code)[arg];
            py_set_attr(o, name, v);
            break;
        }
        case OP_DELETE_ATTR: {
            PyObject *o = vm_pop(f);
            PyStr *name = (PyStr *)code_get_names(f->code)[arg];
            py_set_attr(o, name, 0);
            break;
        }

        case OP_LOAD_SUBSCR: {
            PyObject *k = vm_pop(f);
            PyObject *o = vm_pop(f);
            vm_push(f, py_get_subscr(o, k));
            break;
        }
        case OP_STORE_SUBSCR: {
            PyObject *v = vm_pop(f);
            PyObject *k = vm_pop(f);
            PyObject *o = vm_pop(f);
            py_set_subscr(o, k, v);
            break;
        }
        case OP_DELETE_SUBSCR: {
            PyObject *k = vm_pop(f);
            PyObject *o = vm_pop(f);
            py_set_subscr(o, k, 0);
            break;
        }

        /* Binary ops */
        case OP_BINARY_ADD:      { PyObject *b=vm_pop(f), *a=vm_pop(f); vm_push(f, py_add(a,b)); break; }
        case OP_BINARY_SUB:      { PyObject *b=vm_pop(f), *a=vm_pop(f); vm_push(f, py_sub(a,b)); break; }
        case OP_BINARY_MUL:      { PyObject *b=vm_pop(f), *a=vm_pop(f); vm_push(f, py_mul(a,b)); break; }
        case OP_BINARY_DIV:      { PyObject *b=vm_pop(f), *a=vm_pop(f); vm_push(f, py_div(a,b)); break; }
        case OP_BINARY_MOD:      { PyObject *b=vm_pop(f), *a=vm_pop(f); vm_push(f, py_mod(a,b)); break; }
        case OP_BINARY_FLOORDIV: { PyObject *b=vm_pop(f), *a=vm_pop(f); vm_push(f, py_floordiv(a,b)); break; }
        case OP_BINARY_POWER:    { PyObject *b=vm_pop(f), *a=vm_pop(f); vm_push(f, py_pow(a,b)); break; }
        case OP_BINARY_AND:      { PyObject *b=vm_pop(f), *a=vm_pop(f); vm_push(f, py_bool_new(py_is_truthy(a) && py_is_truthy(b))); break; }
        case OP_BINARY_OR:       { PyObject *b=vm_pop(f), *a=vm_pop(f); vm_push(f, py_bool_new(py_is_truthy(a) || py_is_truthy(b))); break; }
        case OP_BINARY_XOR:      { PyObject *b=vm_pop(f), *a=vm_pop(f); vm_push(f, py_bool_new((py_is_truthy(a) != py_is_truthy(b)))); break; }
        case OP_BINARY_LSHIFT:   { PyObject *b=vm_pop(f), *a=vm_pop(f);
                                    if (a && a->kind==PY_INT && b && b->kind==PY_INT)
                                        vm_push(f, py_int_new(((PyInt*)a)->value << ((PyInt*)b)->value));
                                    else vm_push(f, py_int_new(0)); break; }
        case OP_BINARY_RSHIFT:   { PyObject *b=vm_pop(f), *a=vm_pop(f);
                                    if (a && a->kind==PY_INT && b && b->kind==PY_INT)
                                        vm_push(f, py_int_new(((PyInt*)a)->value >> ((PyInt*)b)->value));
                                    else vm_push(f, py_int_new(0)); break; }

        case OP_UNARY_NEG:    { PyObject *a=vm_pop(f); vm_push(f, py_neg(a)); break; }
        case OP_UNARY_POS:    { PyObject *a=vm_pop(f); vm_push(f, py_pos(a)); break; }
        case OP_UNARY_INVERT: { PyObject *a=vm_pop(f); vm_push(f, py_invert(a)); break; }
        case OP_UNARY_NOT:    { PyObject *a=vm_pop(f); vm_push(f, py_bool_new(!py_is_truthy(a))); break; }

        case OP_COMPARE_EQ:      { PyObject *b=vm_pop(f), *a=vm_pop(f); vm_push(f, py_bool_new(py_eq(a,b))); break; }
        case OP_COMPARE_NE:      { PyObject *b=vm_pop(f), *a=vm_pop(f); vm_push(f, py_bool_new(py_ne(a,b))); break; }
        case OP_COMPARE_LT:      { PyObject *b=vm_pop(f), *a=vm_pop(f); vm_push(f, py_bool_new(py_cmp(a,b)<0)); break; }
        case OP_COMPARE_LE:      { PyObject *b=vm_pop(f), *a=vm_pop(f); vm_push(f, py_bool_new(py_cmp(a,b)<=0)); break; }
        case OP_COMPARE_GT:      { PyObject *b=vm_pop(f), *a=vm_pop(f); vm_push(f, py_bool_new(py_cmp(a,b)>0)); break; }
        case OP_COMPARE_GE:      { PyObject *b=vm_pop(f), *a=vm_pop(f); vm_push(f, py_bool_new(py_cmp(a,b)>=0)); break; }
        case OP_COMPARE_IS:      { PyObject *b=vm_pop(f), *a=vm_pop(f); vm_push(f, py_bool_new(a==b)); break; }
        case OP_COMPARE_ISNOT:   { PyObject *b=vm_pop(f), *a=vm_pop(f); vm_push(f, py_bool_new(a!=b)); break; }
        case OP_COMPARE_IN:      { PyObject *b=vm_pop(f), *a=vm_pop(f); vm_push(f, py_bool_new(py_contains(b,a))); break; }
        case OP_COMPARE_NOTIN:   { PyObject *b=vm_pop(f), *a=vm_pop(f); vm_push(f, py_bool_new(!py_contains(b,a))); break; }

        case OP_JUMP_ABSOLUTE: {
            f->ip = code_get_bc(f->code) + arg;
            break;
        }
        case OP_POP_JUMP_IF_FALSE: {
            PyObject *v = vm_pop(f);
            if (!py_is_truthy(v)) f->ip = code_get_bc(f->code) + arg;
            break;
        }
        case OP_POP_JUMP_IF_TRUE: {
            PyObject *v = vm_pop(f);
            if (py_is_truthy(v)) f->ip = code_get_bc(f->code) + arg;
            break;
        }

        case OP_CALL_FUNCTION: {
            uint16_t nargs = arg;
            /* Pop args right-to-left: TOS = arg[n-1] first */
            PyObject **args = (PyObject **)py_arena_alloc(
                (uint32_t)(nargs * sizeof(PyObject *)), 8);
            for (uint16_t i = nargs; i > 0; i--) args[i - 1] = vm_pop(f);
            PyObject *func = vm_pop(f);
            PyObject *result = py_call(func, args, nargs);
            vm_push(f, result ? result : py_none());
            break;
        }

        case OP_RETURN_VALUE: {
            /* Pop return value from inner frame's own stack and hand it back
             * to py_call via the g_call_result bridge. py_call then pushes
             * the result onto the caller frame's stack itself. */
            PyObject *ret = vm_pop(f);
            g_call_result = ret ? ret : py_none();
            g_last_exception = f->exc;
            /* exit frame loop */
            return 0;
        }

        case OP_BUILD_LIST: {
            PyList *l = (PyList *)py_list_new();
            for (uint16_t i = 0; i < arg; i++)
                py_list_append(l, vm_pop(f));
            vm_push(f, (PyObject *)l);
            break;
        }
        case OP_BUILD_TUPLE: {
            PyObject **items = (PyObject **)py_arena_alloc(
                (uint32_t)(arg * sizeof(PyObject *)), 8);
            for (int16_t i = (int16_t)(arg - 1); i >= 0; i--)
                items[i] = vm_pop(f);
            vm_push(f, py_tuple_new(items, arg));
            break;
        }
        case OP_BUILD_DICT: {
            PyDict *d = (PyDict *)py_dict_new();
            /* arg = number of key/value pairs; pop in reverse order */
            for (uint16_t i = 0; i < arg; i++) {
                PyObject *v = vm_pop(f);
                PyObject *k = vm_pop(f);
                py_dict_set(d, k, v);
            }
            vm_push(f, (PyObject *)d);
            break;
        }
        case OP_BUILD_SET: {
            /* We treat PY_SET as int-backed for now; collect into tuple */
            PyObject **items = (PyObject **)py_arena_alloc(
                (uint32_t)(arg * sizeof(PyObject *)), 8);
            for (int16_t i = (int16_t)(arg - 1); i >= 0; i--)
                items[i] = vm_pop(f);
            vm_push(f, py_set_new());
            break;
        }

        case OP_MAKE_FUNCTION: {
            /* stack: [code] [globals] ...? Actually CPython pushes the
             * function code, MAKE_FUNCTION creates the function object and
             * discards code, keeping globals from the frame. */
            PyObject *code_obj = vm_pop(f);
            PyObject *func = py_function_new((PyCode *)code_obj, f->globals);
            vm_push(f, func);
            break;
        }
        case OP_LOAD_BUILD_CLASS: {
            /* push builtins.__build_class__ — simplified: push class_new_builtin */
            vm_push(f, g_default_builtins);
            break;
        }
        case OP_BUILD_CLASS: {
            /* stack: [ns] [bases] [name] → pop, call __build_class__ */
            PyObject *ns    = vm_pop(f);
            PyObject *bases = vm_pop(f);
            PyObject *name  = vm_pop(f);
            /* Simplified: create class with single base (or None) */
            PyObject *base = py_none();
            if (bases && bases->kind == PY_TUPLE && ((PyTuple *)bases)->len > 0)
                base = ((PyTuple *)bases)->items[0];
            if (bases && bases->kind == PY_LIST && ((PyList *)bases)->len > 0)
                base = ((PyList *)bases)->items[0];
            PyClass *cls = (PyClass *)py_class_new((PyStr *)name, base);
            /* Copy attrs from ns dict */
            if (ns && ns->kind == PY_DICT) {
                PyDict *d = (PyDict *)ns;
                PyObject **slots = PY_DICT_SLOTS(d);
                for (uint32_t i = 0; i < (uint32_t)d->cap * 2; i += 2) {
                    if (slots[i] && slots[i+1])
                        py_set_attr((PyObject *)cls, (PyStr *)slots[i], slots[i+1]);
                }
            }
            vm_push(f, (PyObject *)cls);
            break;
        }

        case OP_POP_TOP:  (void)vm_pop(f); break;
        case OP_DUP_TOP:  { PyObject *t = vm_pop(f); vm_push(f, t); vm_push(f, t); break; }
        case OP_ROT_TWO:  { PyObject *a=vm_pop(f), *b=vm_pop(f); vm_push(f,a); vm_push(f,b); break; }
        case OP_ROT_THREE:{ PyObject *a=vm_pop(f), *b=vm_pop(f), *c=vm_pop(f); vm_push(f,a); vm_push(f,c); vm_push(f,b); break; }

        case OP_IMPORT_NAME: {
            /* Simplified: return a new empty module */
            PyObject *mod_name = vm_pop(f);
            (void)mod_name;
            PyStr *n = (PyStr *)py_str_new((const uint8_t *)"mod", 3);
            vm_push(f, (PyObject *)py_module_new(n));
            break;
        }

        case OP_RAISE_VARARGS: {
            /* arg = number of args to the raise (0 = re-raise, 1 = exc) */
            PyObject *exc = 0;
            if (arg >= 1) exc = vm_pop(f);
            /* For now just record the exception */
            f->exc = exc ? exc : py_none();
            g_last_exception = f->exc;
            /* break frame loop — caller unwinds */
            return -1;
        }

        default:
            /* Unknown opcode — treat as fatal */
            f->exc = py_none();
            return -2;
        }

        /* Stop on explicit exception raised during dispatch */
        if (f->exc) return -1;
    }
}

/* -------------------------------------------------------------------------
 * VM public API
 * ------------------------------------------------------------------------- */

static PyFrame *g_main_frame;   /* currently executing (NULL if none) */

void py_vm_init(void) {
    py_arena_init();

    /* Build default builtins dict */
    g_default_builtins = py_dict_new();
    PyDict *bd = (PyDict *)g_default_builtins;

    /* True / False / None as builtins */
    py_dict_set(bd, (PyObject *)py_str_new((const uint8_t *)"True", 4),  py_true());
    py_dict_set(bd, (PyObject *)py_str_new((const uint8_t *)"False", 5), py_false());
    py_dict_set(bd, (PyObject *)py_str_new((const uint8_t *)"None", 4),  py_none());

    /* RuntimeError as exception class stub (name-only) */
    PyStr *err_name = (PyStr *)py_str_new((const uint8_t *)"RuntimeError", 12);
    py_dict_set(bd, (PyObject *)err_name, (PyObject *)py_class_new(err_name, 0));

    /* Install each builtin function */
    for (uint16_t i = 0; builtin_table[i].name; i++) {
        const char *p = builtin_table[i].name;
        uint16_t l = str_len(p);
        PyStr *n = (PyStr *)py_str_new((const uint8_t *)p, l);
        PyObject *bn = py_builtin_new(n, builtin_table[i].fn);
        py_dict_set(bd, (PyObject *)n, bn);
    }

    /* Default globals dict (empty) */
    g_default_globals = py_dict_new();
    g_last_exception = 0;
    g_frame_top = 0;
    g_main_frame = 0;
}

void py_vm_clear(void) {
    py_arena_reset();
    g_last_exception = 0;
    g_frame_top = 0;
    g_main_frame = 0;
}

int32_t py_vm_exec(const uint8_t *bc, uint32_t bc_len, PyObject *globals) {
    /* Wrap the raw bytecode into a PyCode object on the arena */
    PyCode *code = (PyCode *)py_arena_alloc(sizeof(PyCode) + bc_len, 8);
    code->ob.kind    = PY_CODE;
    code->bc_len     = bc_len;
    code->nconsts    = 0;
    code->nnames     = 0;
    code->nvarnames  = 0;
    code->ncellvars  = 0;
    /* Copy bytecode */
    uint8_t *dst = (uint8_t *)(code + 1);
    for (uint32_t i = 0; i < bc_len; i++) dst[i] = bc[i];

    PyObject *g = globals ? globals : g_default_globals;
    PyFrame *f = vm_make_frame(code, g, g_default_builtins);
    if (!f) return -1;
    g_main_frame = f;
    g_last_exception = 0;

    int32_t rc = py_vm_run_frame(f);
    g_frame_top--;
    g_main_frame = 0;
    if (f->exc) {
        g_last_exception = f->exc;
        return rc ? rc : -1;
    }
    return 0;
}

int32_t py_vm_eval(const uint8_t *bc, uint32_t bc_len) {
    return py_vm_exec(bc, bc_len, g_default_globals);
}

PyObject *py_vm_get_last_exception(void) {
    return g_last_exception;
}
