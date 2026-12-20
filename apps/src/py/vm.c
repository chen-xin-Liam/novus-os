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

/* Same weak memcpy/memcmp arena.c provides; <string.h> does not exist in the
 * freestanding kernel build (gcc host build accepts these declarations too). */
extern void *memcpy(void *dst, const void *src, uint64_t n);
extern int   memcmp(const void *a, const void *b, uint64_t n);

/* -------------------------------------------------------------------------
 * Forward declarations for helpers used in more than one place
 * ------------------------------------------------------------------------- */

static PyObject *py_call(PyObject *func, PyObject **args, uint16_t nargs);

/* Defined further down; used by the binder below once the frame helpers exist. */
static PyObject *call_type_error(void);
static PyObject *call_user_function(PyFunction *fn, PyObject **args, uint16_t nargs,
                                    PyObject **names, PyObject **vals, uint16_t nkw);
/* Same, with keyword arguments: `names[k]` is the spelled name of `vals[k]`.
 * Positional values are `args[0..nargs)`; keyword values live in `vals`, which
 * may point past the positional block of the same array. */
static PyObject *py_call_kw(PyObject *func, PyObject **args, uint16_t nargs,
                            PyObject **names, PyObject **vals, uint16_t nkw);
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

/* Output sink for bi_print. The kernel build uses the console syscall; a
 * host test links its own strong definition of py_out_write and captures the
 * text instead. */
__attribute__((weak))
int64_t py_out_write(const uint8_t *buf, uint64_t len) {
    return nv_sys_console_write(buf, len);
}

static void out_bytes(const char *s, uint64_t len) {
    if (s && len) py_out_write((const uint8_t *)s, len);
}

/* Decimal rendering shared by print(), str() and repr(). The object model has
 * no int→str helper, so the digits are formatted here and the caller decides
 * where the bytes land (console or a Python string). */
static int fmt_int(char *buf, int64_t v) {
    int n = 0;
    uint64_t u;
    if (v < 0) {
        buf[n++] = '-';
        u = (uint64_t)(-(v + 1)) + 1u;
    } else {
        u = (uint64_t)v;
    }
    char tmp[20];
    int t = 0;
    if (u == 0) {
        tmp[t++] = '0';
    } else {
        while (u) { tmp[t++] = (char)('0' + (u % 10)); u /= 10; }
    }
    while (t > 0) buf[n++] = tmp[--t];
    return n;
}

/* Up to 6 decimals, trailing zeros trimmed, but a float always keeps a
 * fractional part: print(1.0) used to say "1", which is the int's spelling. */
static int fmt_float(char *buf, double d) {
    int n = 0;
    if (d != d) { buf[0] = 'n'; buf[1] = 'a'; buf[2] = 'n'; return 3; }
    if (d > 1.0e308 * 10.0) { buf[0] = 'i'; buf[1] = 'n'; buf[2] = 'f'; return 3; }
    if (d < -1.0e308 * 10.0) {
        buf[0] = '-'; buf[1] = 'i'; buf[2] = 'n'; buf[3] = 'f'; return 4;
    }
    int64_t ip = (int64_t)d;
    double frac = d - (double)ip;
    if (frac < 0) frac = -frac;
    char fb[10];
    int fn = 0;
    /* Seven digits, then the seventh rounds into the sixth. Truncating instead
     * printed round(2.567, 2) as "2.569999" (the stored double is
     * 2.56999999999999984) — the value was right, the text looked broken. */
    for (int i = 0; i < 7; i++) {
        frac *= 10.0;
        int digit = (int)frac;
        if (digit < 0) digit = 0;
        if (digit > 9) digit = 9;
        fb[fn++] = (char)('0' + digit);
        frac -= (double)digit;
    }
    if (fb[6] >= '5') {
        int i = 5;
        while (i >= 0 && fb[i] == '9') { fb[i] = '0'; i--; }
        if (i >= 0) fb[i]++;
        else ip += (ip < 0 ? -1 : 1);          /* carry into the integer part */
    }
    if (d < 0 && ip == 0) buf[n++] = '-';
    n += fmt_int(buf + n, ip);
    fn = 6;                                     /* 6 decimals kept */
    while (fn > 1 && fb[fn - 1] == '0') fn--;   /* trim, but keep one digit */
    buf[n++] = '.';
    for (int i = 0; i < fn; i++) buf[n++] = fb[i];
    return n;
}

/* -------------------------------------------------------------------------
 * Text of an object: print(), str() and repr() share one renderer.
 *
 * print() answered "<object>" for every list / tuple / dict / set, str()
 * answered "?" for the same objects, and `print(e)` on a caught exception said
 * "<object>" instead of its message — a program could build a list and never
 * display it. The renderer below walks the object graph; a sink decides where
 * the bytes go (console for print(), a byte buffer for the builtins that must
 * return a string).
 * ------------------------------------------------------------------------- */

typedef void (*ReprSink)(void *ctx, const char *s, uint32_t n);

typedef struct {
    uint8_t *buf;
    uint32_t cap;
    uint32_t len;
} ReprBuf;

/* Deep enough for real programs, shallow enough that a self-referencing
 * container cannot loop forever. */
#define REPR_MAX_DEPTH 5

static void sink_out(void *ctx, const char *s, uint32_t n) {
    (void)ctx;
    out_bytes(s, (uint64_t)n);
}

static void sink_buf(void *ctx, const char *s, uint32_t n) {
    ReprBuf *b = (ReprBuf *)ctx;
    for (uint32_t i = 0; i < n; i++) {
        if (b->len >= b->cap) return;
        b->buf[b->len++] = (uint8_t)s[i];
    }
}

static void rs_obj(ReprSink sink, void *ctx, PyObject *o, int depth, int nested);

static void rs_lit(ReprSink sink, void *ctx, const char *s) {
    uint32_t n = 0;
    while (s[n]) n++;
    sink(ctx, s, n);
}

static void rs_name(ReprSink sink, void *ctx, PyStr *s) {
    if (s) sink(ctx, (const char *)s->data, s->len);
}

/* Quoted string, Python style: single quotes unless the text contains a single
 * quote and no double quote, with CPython's escapes for control bytes. */
static void rs_str(ReprSink sink, void *ctx, PyStr *s) {
    uint8_t has_s = 0, has_d = 0;
    for (uint16_t i = 0; i < s->len; i++) {
        if (s->data[i] == '\'') has_s = 1;
        else if (s->data[i] == '"') has_d = 1;
    }
    char q = (has_s && !has_d) ? '"' : '\'';
    sink(ctx, &q, 1);
    for (uint16_t i = 0; i < s->len; i++) {
        uint8_t c = s->data[i];
        char esc[4];
        if (c == '\\') { esc[0] = '\\'; esc[1] = '\\'; sink(ctx, esc, 2); }
        else if (c == (uint8_t)q) { esc[0] = '\\'; esc[1] = q; sink(ctx, esc, 2); }
        else if (c == '\n') { esc[0] = '\\'; esc[1] = 'n'; sink(ctx, esc, 2); }
        else if (c == '\r') { esc[0] = '\\'; esc[1] = 'r'; sink(ctx, esc, 2); }
        else if (c == '\t') { esc[0] = '\\'; esc[1] = 't'; sink(ctx, esc, 2); }
        else if (c < 0x20 || c == 0x7f) {
            const char *hex = "0123456789abcdef";
            esc[0] = '\\'; esc[1] = 'x';
            esc[2] = hex[c >> 4]; esc[3] = hex[c & 15];
            sink(ctx, esc, 4);
        } else {
            sink(ctx, (const char *)&c, 1);
        }
    }
    sink(ctx, &q, 1);
}

/* Render one object. `nested` is true when the value sits inside a container
 * (or came from repr()), where strings must be quoted. */
/* Name of a bound method id — used by repr only; dispatch goes by id. */
static const char *bm_method_name(uint16_t meth) {
    switch (meth) {
    case PYBM_LIST_APPEND:     return "append";
    case PYBM_LIST_EXTEND:     return "extend";
    case PYBM_LIST_INSERT:     return "insert";
    case PYBM_LIST_POP:        return "pop";
    case PYBM_LIST_REMOVE:     return "remove";
    case PYBM_LIST_CLEAR:      return "clear";
    case PYBM_LIST_INDEX:      return "index";
    case PYBM_LIST_COUNT:      return "count";
    case PYBM_LIST_REVERSE:    return "reverse";
    case PYBM_LIST_COPY:       return "copy";
    case PYBM_LIST_SORT:       return "sort";
    case PYBM_DICT_GET:        return "get";
    case PYBM_DICT_KEYS:       return "keys";
    case PYBM_DICT_VALUES:     return "values";
    case PYBM_DICT_ITEMS:      return "items";
    case PYBM_DICT_POP:        return "pop";
    case PYBM_DICT_SETDEFAULT: return "setdefault";
    case PYBM_DICT_UPDATE:     return "update";
    case PYBM_DICT_CLEAR:      return "clear";
    case PYBM_DICT_COPY:       return "copy";
    case PYBM_STR_SPLIT:       return "split";
    case PYBM_STR_STRIP:       return "strip";
    case PYBM_STR_LSTRIP:      return "lstrip";
    case PYBM_STR_RSTRIP:      return "rstrip";
    case PYBM_STR_UPPER:       return "upper";
    case PYBM_STR_LOWER:       return "lower";
    case PYBM_STR_REPLACE:     return "replace";
    case PYBM_STR_STARTSWITH:  return "startswith";
    case PYBM_STR_ENDSWITH:    return "endswith";
    case PYBM_STR_JOIN:        return "join";
    case PYBM_STR_FIND:        return "find";
    case PYBM_STR_INDEX:       return "index";
    case PYBM_STR_COUNT:       return "count";
    case PYBM_STR_ISDIGIT:     return "isdigit";
    case PYBM_STR_ISALPHA:     return "isalpha";
    case PYBM_STR_ISSPACE:     return "isspace";
    case PYBM_STR_TITLE:       return "title";
    case PYBM_SET_ADD:         return "add";
    case PYBM_SET_DISCARD:     return "discard";
    case PYBM_SET_REMOVE:      return "remove";
    case PYBM_SET_CLEAR:       return "clear";
    case PYBM_SET_COPY:        return "copy";
    case PYBM_SET_UPDATE:      return "update";
    default:                   return 0;
    }
}

static void rs_obj(ReprSink sink, void *ctx, PyObject *o, int depth, int nested) {
    if (!o) { rs_lit(sink, ctx, "None"); return; }
    if (depth > REPR_MAX_DEPTH) { rs_lit(sink, ctx, "..."); return; }
    char nb[24];
    switch (o->kind) {
    case PY_NONE: rs_lit(sink, ctx, "None"); return;
    case PY_BOOL: rs_lit(sink, ctx, o == PY_TRUE_OBJ ? "True" : "False"); return;
    case PY_INT: {
        int n = fmt_int(nb, ((PyInt *)o)->value);
        sink(ctx, nb, (uint32_t)n);
        return;
    }
    case PY_FLOAT: {
        int n = fmt_float(nb, ((PyFloat *)o)->value);
        sink(ctx, nb, (uint32_t)n);
        return;
    }
    case PY_STR:
        if (nested) rs_str(sink, ctx, (PyStr *)o);
        else { PyStr *s = (PyStr *)o; sink(ctx, (const char *)s->data, s->len); }
        return;
    case PY_LIST: {
        PyList *l = (PyList *)o;
        rs_lit(sink, ctx, "[");
        for (uint16_t i = 0; i < l->len; i++) {
            if (i) rs_lit(sink, ctx, ", ");
            rs_obj(sink, ctx, l->items[i], depth + 1, 1);
        }
        rs_lit(sink, ctx, "]");
        return;
    }
    case PY_TUPLE: {
        PyTuple *t = (PyTuple *)o;
        rs_lit(sink, ctx, "(");
        for (uint16_t i = 0; i < t->len; i++) {
            if (i) rs_lit(sink, ctx, ", ");
            rs_obj(sink, ctx, t->items[i], depth + 1, 1);
        }
        /* `(1,)` — a one-element tuple needs the comma or it reads as a group. */
        if (t->len == 1) rs_lit(sink, ctx, ",");
        rs_lit(sink, ctx, ")");
        return;
    }
    case PY_SET:
    case PY_DICT: {
        PyDict *d = (PyDict *)o;
        if (o->kind == PY_SET && d->len == 0) { rs_lit(sink, ctx, "set()"); return; }
        rs_lit(sink, ctx, "{");
        /* Walk the insertion-order array, not the bucket table: CPython has
         * printed dicts in insertion order since 3.7, and bucket order made
         * `{'q': 2, 'p': 1}` come out as `{'q': 2, 'p': 1}`-ish noise that did
         * not match the source. */
        for (uint16_t i = 0; i < d->len; i++) {
            PyObject *k = py_dict_key_at(d, i);
            if (!k) continue;
            if (i) rs_lit(sink, ctx, ", ");
            rs_obj(sink, ctx, k, depth + 1, 1);
            if (o->kind == PY_DICT) {
                rs_lit(sink, ctx, ": ");
                rs_obj(sink, ctx, py_dict_get(d, k), depth + 1, 1);
            }
        }
        rs_lit(sink, ctx, "}");
        return;
    }
    case PY_EXCEPTION: {
        PyException *e = (PyException *)o;
        PyObject *args = e->args;
        uint16_t n = 0;
        if (args && args->kind == PY_TUPLE) n = ((PyTuple *)args)->len;
        if (!nested) {
            /* str(exc): the message itself. No args -> nothing, one arg -> str
             * of it, several -> the args tuple. */
            if (n == 0) return;
            if (n == 1) { rs_obj(sink, ctx, ((PyTuple *)args)->items[0], depth + 1, 0); return; }
            rs_obj(sink, ctx, args, depth + 1, 1);
            return;
        }
        rs_name(sink, ctx, e->cls ? e->cls->name : 0);
        rs_lit(sink, ctx, "(");
        for (uint16_t i = 0; i < n; i++) {
            if (i) rs_lit(sink, ctx, ", ");
            rs_obj(sink, ctx, ((PyTuple *)args)->items[i], depth + 1, 1);
        }
        rs_lit(sink, ctx, ")");
        return;
    }
    case PY_CLASS:
        rs_lit(sink, ctx, "<class '");
        rs_name(sink, ctx, ((PyClass *)o)->name);
        rs_lit(sink, ctx, "'>");
        return;
    case PY_INSTANCE: {
        PyInstance *inst = (PyInstance *)o;
        rs_lit(sink, ctx, "<");
        if (inst->cls) rs_name(sink, ctx, inst->cls->name);
        rs_lit(sink, ctx, " object>");
        return;
    }
    case PY_MODULE:
        rs_lit(sink, ctx, "<module '");
        rs_name(sink, ctx, ((PyModule *)o)->name);
        rs_lit(sink, ctx, "'>");
        return;
    case PY_BOUND_METHOD: {
        PyBoundMethod *bm = (PyBoundMethod *)o;
        if (bm->meth == PYBM_USER) {
            /* A Python method, not one of the builtin tables: printing it as
             * "<built-in method>" would be a lie. */
            rs_lit(sink, ctx, "<bound method of ");
            if (bm->self && bm->self->kind == PY_INSTANCE) {
                PyInstance *bi = (PyInstance *)bm->self;
                if (bi->cls) rs_name(sink, ctx, bi->cls->name);
            }
            rs_lit(sink, ctx, ">");
            return;
        }
        const char *nm = bm_method_name(bm->meth);
        rs_lit(sink, ctx, "<built-in method ");
        if (nm) sink(ctx, nm, str_len(nm));
        rs_lit(sink, ctx, ">");
        return;
    }
    }
    rs_lit(sink, ctx, "<object>");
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

/* co_cellvars then co_freevars: the locals of this code object that a nested
 * function captured, and the names it takes from the frame that created it. */
static inline PyObject **code_get_cellnames(PyCode *code) {
    return code_get_varnames(code) + code->nvarnames;
}

static inline PyObject **code_get_freenames(PyCode *code) {
    return code_get_cellnames(code) + code->ncellvars;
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

static int vm_frame_cells_init(PyFrame *f);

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
    f->nblocks  = 0;
    f->ret_pending = 0;
    f->ret_set  = 0;
    f->jump_target = 0;
    f->jump_set = 0;
    f->ns       = 0;
    f->closure  = 0;
    for (int i = 0; i < PY_LOCAL_SIZE; i++) f->cells[i] = 0;
    /* Locals that a nested def captures need a cell from the start. Done here
     * so no caller can forget it; a code object without cells hits n == 0. */
    if (vm_frame_cells_init(f) < 0) {
        g_frame_top--;
        return 0;
    }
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
 * Cells and closures
 *
 * A local that a nested `def` / `class` reads must outlive the frame that binds
 * it, so it cannot stay in locals[]. Those locals are *cells*: a one-slot list
 * (`len == 0` means "not bound yet"). The defining frame keeps one per
 * co_cellvars entry, the nested code object lists the name in co_freevars and
 * reaches the very same list through the closure tuple it was created with.
 * Before this the compiler emitted a stub for `nonlocal` and every nested
 * function read an outer local as a global — NameError at run time.
 * ------------------------------------------------------------------------- */

static PyObject *cell_new(void) {
    return py_list_new();
}

static PyObject *cell_get(PyObject *cell) {
    PyList *l = (PyList *)cell;
    if (!l || l->len == 0) return 0;
    return l->items[0];
}

static void cell_set(PyObject *cell, PyObject *v) {
    PyList *l = (PyList *)cell;
    if (!l) return;
    if (l->len == 0) py_list_append(l, v ? v : py_none());
    else l->items[0] = v ? v : py_none();
}

static void cell_clear(PyObject *cell) {
    PyList *l = (PyList *)cell;
    if (l) l->len = 0;
}

/* Create the frame's own cells (co_cellvars). Values stay unbound until the
 * caller has copied the arguments in — see vm_frame_cells_bind(). */
static int vm_frame_cells_init(PyFrame *f) {
    PyCode *c = f->code;
    uint16_t n = c ? c->ncellvars : 0;
    if (n > PY_LOCAL_SIZE) n = PY_LOCAL_SIZE;
    for (uint16_t i = 0; i < n; i++) {
        f->cells[i] = cell_new();
        if (!f->cells[i]) return -1;
    }
    return 0;
}

/* A parameter that a nested function captured is bound by the caller into
 * locals[i]; move that value into the cell so both views agree (all bytecode
 * accesses to a captured local were rewritten to the DEREF opcodes). */
static void vm_frame_cells_bind(PyFrame *f) {
    PyCode *c = f->code;
    uint16_t n = c ? c->ncellvars : 0;
    if (n > PY_LOCAL_SIZE) n = PY_LOCAL_SIZE;
    PyObject **cn = code_get_cellnames(c);
    PyObject **vn = code_get_varnames(c);
    for (uint16_t i = 0; i < n; i++) {
        if (!f->cells[i] || !cn[i]) continue;
        for (uint16_t j = 0; j < c->nvarnames && j < PY_LOCAL_SIZE; j++) {
            if (vn[j] && py_eq(vn[j], cn[i])) {
                if (f->locals[j]) cell_set(f->cells[i], f->locals[j]);
                break;
            }
        }
    }
}

/* Resolve a name to the cell behind it: this frame's own cell first, then the
 * closure tuple the enclosing frame handed in. */
static PyObject *vm_cell_by_name(PyFrame *f, PyStr *name) {
    PyCode *c = f->code;
    if (!c || !name) return 0;
    PyObject **cn = code_get_cellnames(c);
    uint16_t nc = c->ncellvars;
    if (nc > PY_LOCAL_SIZE) nc = PY_LOCAL_SIZE;
    for (uint16_t i = 0; i < nc; i++) {
        if (cn[i] && py_eq(cn[i], (PyObject *)name)) return f->cells[i];
    }
    PyObject **fn = code_get_freenames(c);
    for (uint16_t i = 0; i < c->nfreevars; i++) {
        if (!fn[i] || !py_eq(fn[i], (PyObject *)name)) continue;
        PyTuple *cl = (PyTuple *)f->closure;
        if (!cl || i >= cl->len) return 0;
        return cl->items[i];
    }
    return 0;
}

/* Build the closure tuple a nested code object needs, using the cells of the
 * frame that is about to create it. Returns NULL on success-with-no-closure and
 * also on failure; `missing` tells the two apart (it names the free variable
 * that no enclosing frame had bound). */
static PyObject *vm_build_closure(PyFrame *f, PyCode *child, PyStr **missing) {
    if (missing) *missing = 0;
    if (!child || child->nfreevars == 0) return 0;
    uint16_t n = child->nfreevars;
    if (n > PY_LOCAL_SIZE) n = PY_LOCAL_SIZE;
    PyObject *items[PY_LOCAL_SIZE];
    PyObject **fn = code_get_freenames(child);
    for (uint16_t i = 0; i < n; i++) {
        items[i] = vm_cell_by_name(f, (PyStr *)fn[i]);
        if (!items[i]) {
            if (missing) *missing = (PyStr *)fn[i];
            return 0;
        }
    }
    return py_tuple_new(items, n);
}

/* -------------------------------------------------------------------------
 * Exception unwinding
 *
 * `try` compiles to SETUP_FINALLY <handler> … POP_FINALLY, so the frame keeps
 * a small block stack. When an exception is live (f->exc) the innermost block
 * wins: cut the operand stack back to where SETUP_FINALLY recorded it, push
 * the exception object as the handler's working value and resume there. With
 * no block left the exception leaves the frame, which is what py_call turns
 * into a NULL return for the caller.
 *
 * Before this existed the compiler emitted SETUP_FINALLY/POP_FINALLY but the
 * VM had no case for them, so the first `try:` in any program died with
 * "unknown opcode" (rc=-2) — and the handler bodies were emitted inline,
 * meaning a working no-op would still have run every clause unconditionally.
 * ------------------------------------------------------------------------- */

static int vm_unwind(PyFrame *f) {
    if (!f->exc) return 0;
    if (f->nblocks == 0) return -1;
    PyBlock b = f->blocks[--f->nblocks];
    PyObject *exc = f->exc;
    f->exc = 0;
    /* An exception outranks a pending return or jump: `try: return 1
     * finally: raise X` has to propagate X, not return 1, and a `break` whose
     * finally body raises never gets to break at all. */
    f->ret_pending = 0;
    f->ret_set = 0;
    f->jump_set = 0;
    f->sp = b.sp;
    f->ip = code_get_bc(f->code) + b.target;
    vm_push(f, exc);
    return 0;
}

/* Start unwinding a `return` or a `break` / `continue` (OP_JUMP_UNWIND)
 * through the frame's block stack.
 * Except blocks are simply dropped (their handler must not run), a finally
 * block is entered the same way an exception would enter it — the trailing
 * `RAISE_VARARGS 1` of that body then turns back into whatever was pending
 * (ret_set -> return, jump_set -> jump) because both flags are still up.
 * Returns 1 when no finally block is left, i.e. the caller may act on the
 * pending return / jump. */
static int vm_run_finally(PyFrame *f) {
    while (f->nblocks > 0) {
        PyBlock b = f->blocks[--f->nblocks];
        if (b.kind != PY_BLOCK_FINALLY) continue;
        f->sp = b.sp;
        f->ip = code_get_bc(f->code) + b.target;
        /* The finally body ends with RAISE 1, which pops one value. */
        vm_push(f, py_none());
        return 0;
    }
    return 1;
}

/* -------------------------------------------------------------------------
 * Built-in functions (C implementations)
 * ------------------------------------------------------------------------- */

/* Forward declaration of PyBuiltinFn signature matching py.h */

static PyObject *bi_print(PyObject *args, uint16_t nargs) {
    /* str() of every argument, single spaces between them */
    for (uint16_t i = 0; i < nargs; i++) {
        if (i > 0) out_bytes(" ", 1);
        rs_obj(sink_out, 0, ((PyObject **)args)[i], 0, 0);
    }
    out_bytes("\n", 1);
    return py_none();
}

/* -------------------------------------------------------------------------
 * Keyword arguments
 * ------------------------------------------------------------------------- */

/* Value of the keyword called `name`, or 0 when it was not passed. */
static PyObject *kw_lookup(PyObject **names, PyObject **vals, uint16_t nkw,
                           const char *name, uint16_t len) {
    PyObject *want = py_str_new((const uint8_t *)name, len);
    for (uint16_t i = 0; i < nkw; i++) {
        if (names[i] && py_eq(names[i], want)) return vals[i];
    }
    return 0;
}

/* print(..., sep=, end=). Every other keyword (file, flush) is accepted and
 * ignored, which is what the console printer can honour anyway. */
static PyObject *bi_print_kw(PyObject **args, uint16_t nargs,
                             PyObject **names, PyObject **vals, uint16_t nkw) {
    PyObject *sep = kw_lookup(names, vals, nkw, "sep", 3);
    PyObject *end = kw_lookup(names, vals, nkw, "end", 3);
    /* sep=None / end=None mean "use the default", exactly like CPython. */
    if (sep && sep->kind == PY_NONE) sep = 0;
    if (end && end->kind == PY_NONE) end = 0;
    for (uint16_t i = 0; i < nargs; i++) {
        if (i > 0) {
            if (sep) rs_obj(sink_out, 0, sep, 0, 0);
            else out_bytes(" ", 1);
        }
        rs_obj(sink_out, 0, args[i], 0, 0);
    }
    if (end) rs_obj(sink_out, 0, end, 0, 0);
    else out_bytes("\n", 1);
    return py_none();
}

/* bm_error/bm_int/bm_is_space are defined further down; the builtins above
 * them need to report real errors instead of answering 0. */
static PyObject *bm_error(const char *name, uint16_t len);
static int bm_int(PyObject *o, int64_t *out);
static int bm_is_space(uint8_t c);

static PyObject *bi_len(PyObject *args, uint16_t nargs) {
    (void)nargs;
    PyObject *a = ((PyObject **)args)[0];
    int64_t out = 0;
    if (a && py_len(a, &out) == 0) return py_int_new(out);
    return py_int_new(0);
}

static int bm_is_space(uint8_t c);

/* Parse a decimal integer out of a str. Returns 0 and fills *out on success,
 * -1 when the text is not a number. The old code read digits until the first
 * non-digit and ignored everything else, so int("abc") was 0, int("12abc")
 * was 12 and int(" 42 ") was 0 — three wrong answers with no error. */
static int parse_int_str(const uint8_t *p, uint16_t len, int64_t *out) {
    uint16_t i = 0;
    while (i < len && bm_is_space(p[i])) i++;
    int neg = 0;
    if (i < len && (p[i] == '+' || p[i] == '-')) { neg = (p[i] == '-'); i++; }
    if (i >= len) return -1;
    int64_t v = 0;
    int any = 0;
    while (i < len && p[i] >= '0' && p[i] <= '9') {
        int d = p[i] - '0';
        if (v > (INT64_MAX - d) / 10) return -1;      /* does not fit int64 */
        v = v * 10 + d;
        any = 1;
        i++;
    }
    if (!any) return -1;
    while (i < len && bm_is_space(p[i])) i++;
    if (i != len) return -1;                          /* trailing junk */
    *out = neg ? -v : v;
    return 0;
}

static double parse_pow10(int e) {
    double r = 1.0;
    while (e > 0) { r *= 10.0; e--; }
    while (e < 0) { r /= 10.0; e++; }
    return r;
}

/* Parse a decimal float out of a str: [+-]digits[.digits][e[+-]digits], with
 * surrounding blanks allowed. float("1.5") used to be 0.0 because only int and
 * bool arguments were looked at. */
static int parse_float_str(const uint8_t *p, uint16_t len, double *out) {
    uint16_t i = 0;
    while (i < len && bm_is_space(p[i])) i++;
    int neg = 0;
    if (i < len && (p[i] == '+' || p[i] == '-')) { neg = (p[i] == '-'); i++; }
    double v = 0.0;
    int any = 0, fracdigits = 0;
    while (i < len && p[i] >= '0' && p[i] <= '9') { v = v * 10.0 + (p[i] - '0'); any = 1; i++; }
    if (i < len && p[i] == '.') {
        i++;
        while (i < len && p[i] >= '0' && p[i] <= '9') {
            v = v * 10.0 + (p[i] - '0');
            fracdigits++;
            any = 1;
            i++;
        }
    }
    if (!any) return -1;
    int expn = 0;
    if (i < len && (p[i] == 'e' || p[i] == 'E')) {
        i++;
        int esign = 1;
        if (i < len && (p[i] == '+' || p[i] == '-')) { esign = (p[i] == '-') ? -1 : 1; i++; }
        int ev = 0, ed = 0;
        while (i < len && p[i] >= '0' && p[i] <= '9') {
            if (ev < 100000) ev = ev * 10 + (p[i] - '0');
            ed = 1;
            i++;
        }
        if (!ed) return -1;
        expn = esign * ev;
    }
    while (i < len && bm_is_space(p[i])) i++;
    if (i != len) return -1;
    expn -= fracdigits;
    if (expn > 400) expn = 400;
    else if (expn < -400) expn = -400;
    v *= parse_pow10(expn);
    *out = neg ? -v : v;
    return 0;
}

/* int(x, base): `int('ff', 16)` was a ValueError because the second argument
 * was never read at all — bi_int() cast nargs away and always parsed base 10.
 * Base 0 means "take it from the prefix", and an explicit 2/8/16 also accepts
 * the matching prefix, exactly like CPython. */
static int digit_val(uint8_t c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'z') return c - 'a' + 10;
    if (c >= 'A' && c <= 'Z') return c - 'A' + 10;
    return -1;
}

static int parse_int_str_base(const uint8_t *p, uint16_t len, int base, int64_t *out) {
    uint16_t i = 0;
    while (i < len && bm_is_space(p[i])) i++;
    int neg = 0;
    if (i < len && (p[i] == '+' || p[i] == '-')) { neg = (p[i] == '-'); i++; }
    if (base == 0) {
        base = 10;
        if (i + 1 < len && p[i] == '0') {
            uint8_t c = p[i + 1];
            if (c == 'x' || c == 'X') { base = 16; i += 2; }
            else if (c == 'o' || c == 'O') { base = 8; i += 2; }
            else if (c == 'b' || c == 'B') { base = 2; i += 2; }
        }
    } else if (base == 16 || base == 8 || base == 2) {
        if (i + 1 < len && p[i] == '0') {
            uint8_t c = p[i + 1];
            if ((base == 16 && (c == 'x' || c == 'X')) ||
                (base == 8  && (c == 'o' || c == 'O')) ||
                (base == 2  && (c == 'b' || c == 'B'))) i += 2;
        }
    }
    int64_t v = 0;
    int any = 0;
    while (i < len) {
        uint8_t c = p[i];
        if (c == '_') { i++; continue; }             /* 1_000 / 0xff_ff */
        int d = digit_val(c);
        if (d < 0 || d >= base) break;
        if (v > (INT64_MAX - d) / base) return -1;   /* does not fit int64 */
        v = v * base + d;
        any = 1;
        i++;
    }
    if (!any) return -1;
    while (i < len && bm_is_space(p[i])) i++;
    if (i != len) return -1;                          /* trailing junk */
    *out = neg ? -v : v;
    return 0;
}

static PyObject *bi_int(PyObject *args, uint16_t nargs) {
    PyObject *a = ((PyObject **)args)[0];
    int have_base = 0;
    int64_t base = 10;
    if (nargs >= 2) {
        PyObject *b = ((PyObject **)args)[1];
        if (!b || (b->kind != PY_INT && b->kind != PY_BOOL)) return bm_error("TypeError", 9);
        base = (b->kind == PY_INT) ? ((PyInt *)b)->value : (b == PY_TRUE_OBJ ? 1 : 0);
        have_base = 1;
        /* CPython: a base only pairs with a string; int(3, 10) is a TypeError. */
        if (a && a->kind != PY_STR) return bm_error("TypeError", 9);
        if (base != 0 && (base < 2 || base > 36)) return bm_error("ValueError", 10);
    }
    if (!a) return py_int_new(0);
    if (a->kind == PY_INT) return a;
    if (a->kind == PY_FLOAT) return py_int_new((int64_t)((PyFloat *)a)->value);
    if (a->kind == PY_BOOL)  return py_int_new(a == PY_TRUE_OBJ ? 1 : 0);
    if (a->kind == PY_STR) {
        PyStr *s = (PyStr *)a;
        int64_t v = 0;
        /* No base given: CPython still accepts underscores (`int('1_000')`),
         * which the decimal-only parser rejected as trailing junk. */
        if (have_base ? (parse_int_str_base(s->data, s->len, (int)base, &v) < 0)
                      : (parse_int_str_base(s->data, s->len, 10, &v) < 0))
            return bm_error("ValueError", 10);
        return py_int_new(v);
    }
    return bm_error("TypeError", 9);
}

static PyObject *bi_float(PyObject *args, uint16_t nargs) {
    (void)nargs;
    PyObject *a = ((PyObject **)args)[0];
    if (!a) return py_float_new(0.0);
    if (a->kind == PY_FLOAT) return a;
    if (a->kind == PY_INT)  return py_float_new((double)((PyInt *)a)->value);
    if (a->kind == PY_BOOL) return py_float_new(a == PY_TRUE_OBJ ? 1.0 : 0.0);
    if (a->kind == PY_STR) {
        PyStr *s = (PyStr *)a;
        double v = 0.0;
        if (parse_float_str(s->data, s->len, &v) < 0) return bm_error("ValueError", 10);
        return py_float_new(v);
    }
    return bm_error("TypeError", 9);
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
    uint8_t buf[384];
    ReprBuf b;
    b.buf = buf; b.cap = sizeof(buf); b.len = 0;
    rs_obj(sink_buf, &b, a, 0, 0);
    return py_str_new(buf, (uint16_t)b.len);
}

/* Every element of any iterable, in iteration order. Returns NULL when the
 * argument is not iterable at all, which the callers turn into TypeError.
 *
 * list()/tuple() used to unpack only list and tuple, so `list("abc")` and
 * `list({1: 2})` came back empty instead of iterating — an empty result that
 * looked like an empty input. */
static PyList *bi_materialize(PyObject *a) {
    PyObject *it = a ? py_iter_new(a) : 0;
    if (!it) return 0;
    PyList *out = (PyList *)py_list_new();
    if (!out) return 0;
    PyObject *v;
    while ((v = py_iter_next(it)) != 0) {
        if (py_list_append(out, v) < 0) return 0;
    }
    return out;
}

static PyObject *bi_list(PyObject *args, uint16_t nargs) {
    if (!args || nargs == 0) return py_list_new();
    PyList *l = bi_materialize(((PyObject **)args)[0]);
    if (!l) return bm_error("TypeError", 9);
    return (PyObject *)l;
}

static PyObject *bi_tuple(PyObject *args, uint16_t nargs) {
    if (!args || nargs == 0) return py_tuple_new(NULL, 0);
    PyObject *a = ((PyObject **)args)[0];
    if (a && a->kind == PY_TUPLE) return a;   /* CPython returns the same object */
    PyList *l = bi_materialize(a);
    if (!l) return bm_error("TypeError", 9);
    if (l->len == 0) return py_tuple_new(NULL, 0);
    PyObject **items = (PyObject **)py_arena_alloc((uint32_t)l->len * 8, 8);
    if (!items) return bm_error("MemoryError", 11);
    for (uint16_t i = 0; i < l->len; i++) items[i] = l->items[i];
    return py_tuple_new(items, l->len);
}

static PyObject *bi_dict(PyObject *args, uint16_t nargs) {
    PyObject *d = py_dict_new();
    if (!d) return bm_error("MemoryError", 11);
    if (!args || nargs == 0) return d;
    PyObject *a = ((PyObject **)args)[0];
    /* dict(other) copies a mapping; any other iterable is read as (key, value)
     * pairs, like CPython. */
    if (a && a->kind == PY_DICT) {
        PyDict *src = (PyDict *)a;
        uint16_t cnt = py_dict_len(src);
        for (uint16_t i = 0; i < cnt; i++) {
            PyObject *k = py_dict_key_at(src, i);
            if (!k) continue;
            if (py_dict_set((PyDict *)d, k, py_dict_get(src, k)) < 0)
                return bm_error("MemoryError", 11);
        }
        return d;
    }
    PyList *l = bi_materialize(a);
    if (!l) return bm_error("TypeError", 9);
    for (uint16_t i = 0; i < l->len; i++) {
        PyObject *pair = l->items[i];
        PyObject *k = 0, *v = 0;
        if (pair && pair->kind == PY_LIST && ((PyList *)pair)->len == 2) {
            k = ((PyList *)pair)->items[0]; v = ((PyList *)pair)->items[1];
        } else if (pair && pair->kind == PY_TUPLE && ((PyTuple *)pair)->len == 2) {
            k = ((PyTuple *)pair)->items[0]; v = ((PyTuple *)pair)->items[1];
        } else {
            return bm_error("ValueError", 10);
        }
        if (py_dict_set((PyDict *)d, k, v) < 0) return bm_error("MemoryError", 11);
    }
    return d;
}

static PyObject *bi_set(PyObject *args, uint16_t nargs) {
    PyObject *s = py_set_new();
    if (!s) return bm_error("MemoryError", 11);
    if (!args || nargs == 0) return s;
    /* set([1, 2, 2]) was an empty set: the argument was dropped entirely. */
    PyList *l = bi_materialize(((PyObject **)args)[0]);
    if (!l) return bm_error("TypeError", 9);
    for (uint16_t i = 0; i < l->len; i++) {
        if (py_dict_set((PyDict *)s, l->items[i], 0) < 0)
            return bm_error("MemoryError", 11);
    }
    return s;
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
    /* `range(5000)` used to be cut down to 4096 elements silently, so len()
     * and every loop bound came out short with nothing to show for it. The
     * arena cannot hold an unbounded range, so refuse loudly instead. */
    if (count > 4096) return bm_error("MemoryError", 11);
    PyObject **items = (PyObject **)py_arena_alloc((uint32_t)(count * sizeof(PyObject *)), 8);
    if (count > 0 && !items) return bm_error("MemoryError", 11);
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

/* pow(base, exp[, mod]) and divmod(a, b).
 *
 * Both were missing from builtin_table even though the Rust name table lists
 * them, so `pow(2, 10)` and `divmod(7, 2)` died with
 *     uncaught NameError: name 'pow' is not defined
 * The operators behind them existed the whole time (py_pow_err, py_floordiv,
 * py_mod), so these are thin wrappers that turn the operator results into the
 * values and errors CPython reports — including the three-argument modular form
 * that has no operator at all. */
static PyObject *bi_divmod(PyObject *args, uint16_t nargs) {
    PyObject **a = (PyObject **)args;
    PyObject *q, *r, *items[2];

    if (nargs != 2) return call_type_error();
    q = py_floordiv(a[0], a[1]);
    if (!q) {
        /* The operator cannot say why it failed; a zero divisor is the one
         * case with its own exception. */
        if (!py_is_truthy(a[1])) return bm_error("ZeroDivisionError", 17);
        return bm_error("TypeError", 9);
    }
    r = py_mod(a[0], a[1]);
    if (!r) return bm_error("TypeError", 9);
    items[0] = q;
    items[1] = r;
    return py_tuple_new(items, 2);
}

static PyObject *bi_pow(PyObject *args, uint16_t nargs) {
    PyObject **a = (PyObject **)args;

    if (nargs == 2) {
        int err = PY_NUM_OK;
        PyObject *r = py_pow_err(a[0], a[1], &err);
        if (r) return r;
        if (err == PY_NUM_ZDIV)     return bm_error("ZeroDivisionError", 17);
        if (err == PY_NUM_OVERFLOW) return bm_error("OverflowError", 13);
        if (err == PY_NUM_VALUE)    return bm_error("ValueError", 10);
        return bm_error("TypeError", 9);
    }
    if (nargs == 3) {
        /* Modular exponentiation. CPython only accepts integers here, refuses
         * a zero modulus with ValueError, and a negative exponent needs a
         * modular inverse this VM does not have. */
        int64_t base, exp, mod;
        unsigned __int128 acc = 1, b, m;
        uint64_t e;

        if (!bm_int(a[0], &base) || !bm_int(a[1], &exp) || !bm_int(a[2], &mod)) {
            return bm_error("TypeError", 9);
        }
        if (mod == 0) return bm_error("ValueError", 10);
        if (exp < 0) return bm_error("ValueError", 10);
        m = (unsigned __int128)(mod < 0 ? -mod : mod);
        b = (unsigned __int128)((base % mod + mod) % mod);
        e = (uint64_t)exp;
        while (e != 0u) {
            if (e & 1u) acc = (acc * b) % m;
            b = (b * b) % m;
            e >>= 1;
        }
        /* CPython's result carries the sign of the modulus. */
        if (mod < 0 && acc != 0) acc = m - acc;
        return py_int_new((int64_t)acc);
    }
    return call_type_error();
}

/* max()/min(): with two or more arguments the answer is one of the arguments,
 * with exactly one argument that argument is an iterable to walk. The old
 * code always compared the arguments, so `max(nums)` returned the list itself
 * (`16 [2, 5, 9] [2, 5, 9]` for sum/max/min) instead of its largest element. */
static PyObject *bi_extreme_key(PyObject **argv, uint16_t nargs, int want_max,
                                PyObject *keyfn) {
    /* `key=` compares the images instead of the elements, like sorted() does.
     * Without it `min(['bb', 'a'], key=len)` raised TypeError even though
     * `min(['bb', 'a'])` worked: the keyword had nowhere to go. */
    if (!argv || nargs == 0) return bm_error("TypeError", 9);
    if (nargs == 1) {
        PyObject *it = py_iter_new(argv[0]);
        if (!it) return bm_error("TypeError", 9);   /* not iterable */
        PyObject *best = 0, *best_key = 0, *v;
        while ((v = py_iter_next(it)) != 0) {
            PyObject *k = v;
            if (keyfn) {
                PyObject *kargv[1];
                kargv[0] = v;
                k = py_call(keyfn, kargv, 1);
                if (!k) return 0;               /* exception already pending */
            }
            if (!best) { best = v; best_key = k; continue; }
            int c = py_cmp(k, best_key);
            if (want_max ? (c > 0) : (c < 0)) { best = v; best_key = k; }
        }
        if (!best) return bm_error("ValueError", 10);   /* empty sequence */
        return best;
    }
    PyObject *best = argv[0], *best_key = argv[0];
    if (keyfn) {
        PyObject *kargv[1];
        kargv[0] = argv[0];
        best_key = py_call(keyfn, kargv, 1);
        if (!best_key) return 0;
    }
    for (uint16_t i = 1; i < nargs; i++) {
        PyObject *k = argv[i];
        if (keyfn) {
            PyObject *kargv[1];
            kargv[0] = argv[i];
            k = py_call(keyfn, kargv, 1);
            if (!k) return 0;
        }
        int c = py_cmp(k, best_key);
        if (want_max ? (c > 0) : (c < 0)) { best = argv[i]; best_key = k; }
    }
    return best;
}

static PyObject *bi_extreme(PyObject *args, uint16_t nargs, int want_max) {
    return bi_extreme_key((PyObject **)args, nargs, want_max, 0);
}

static PyObject *bi_max(PyObject *args, uint16_t nargs) {
    return bi_extreme(args, nargs, 1);
}

static PyObject *bi_min(PyObject *args, uint16_t nargs) {
    return bi_extreme(args, nargs, 0);
}

/* sum(iterable[, start]). The old loop only added PY_INT elements and dropped
 * everything else, so `sum([1.5, 2.5])` was 2 and `sum(["a"])` was 0 without
 * a word. Non-numbers are a TypeError, like CPython; floats accumulate as
 * floats and the start value is honoured. */
static PyObject *bi_sum(PyObject *args, uint16_t nargs) {
    if (!args || nargs < 1) return bm_error("TypeError", 9);
    PyObject *it = py_iter_new(((PyObject **)args)[0]);
    if (!it) return bm_error("TypeError", 9);
    PyObject *acc = (nargs >= 2) ? ((PyObject **)args)[1] : py_int_new(0);
    if (!acc) return bm_error("TypeError", 9);
    /* CPython explicitly refuses str here: sum() is not a join. */
    if (acc->kind == PY_STR || acc->kind == PY_LIST || acc->kind == PY_TUPLE)
        return bm_error("TypeError", 9);
    PyObject *v;
    while ((v = py_iter_next(it)) != 0) {
        if (!v) return bm_error("TypeError", 9);
        if (v->kind == PY_BOOL)
            v = py_int_new(v == PY_TRUE_OBJ ? 1 : 0);
        if (v->kind != PY_INT && v->kind != PY_FLOAT) return bm_error("TypeError", 9);
        PyObject *n = py_add(acc, v);
        if (!n) return bm_error("MemoryError", 11);
        acc = n;
    }
    return acc;
}

static int fmt_float_prec(char *buf, double d, int prec);   /* defined below */

/* Round half to even, like CPython's round(). There is no libm on this target,
 * so the fraction comes out of the int64 conversion instead of floor()/rint().
 * The old code rounded halves away from zero and ignored ndigits entirely:
 * round(2.5) was 3 (CPython 2) and round(2.567, 2) was 3 (CPython 2.57). */
static double bi_round_half_even(double v) {
    if (v != v) return v;                          /* NaN passes through */
    double mag = v < 0 ? -v : v;
    if (mag >= 4503599627370496.0) return v;       /* 2^52: already integral */
    int64_t i = (int64_t)mag;                      /* truncates toward zero */
    double frac = mag - (double)i;
    int64_t r;
    if (frac > 0.5) r = i + 1;
    else if (frac < 0.5) r = i;
    else r = (i & 1) ? i + 1 : i;                  /* tie -> nearest even */
    return v < 0 ? -(double)r : (double)r;
}

static PyObject *bi_round(PyObject *args, uint16_t nargs) {
    if (!args || nargs < 1) return bm_error("TypeError", 9);
    PyObject *a = ((PyObject **)args)[0];
    if (!a) return bm_error("TypeError", 9);
    int have_nd = 0;
    int64_t nd = 0;
    if (nargs >= 2) {
        if (!bm_int(((PyObject **)args)[1], &nd)) return bm_error("TypeError", 9);
        have_nd = 1;
    }
    if (a->kind == PY_BOOL) return py_int_new(a == PY_TRUE_OBJ ? 1 : 0);
    if (a->kind == PY_INT) {
        int64_t v = ((PyInt *)a)->value;
        if (!have_nd || nd >= 0) return py_int_new(v);   /* already integral */
        if (nd <= -19) return py_int_new(0);             /* coarser than int64 */
        int64_t p = 1;
        for (int64_t k = 0; k < -nd; k++) p *= 10;
        int64_t q = v / p, r = v % p;
        int64_t ar = r < 0 ? -r : r;
        int64_t aq = q < 0 ? -q : q;
        int64_t half = p / 2;
        /* Ties go to the even quotient: round(150, -2) == 200, round(250, -2) == 200. */
        if (ar > half || (ar == half && (aq & 1))) q += (v < 0 ? -1 : 1);
        return py_int_new(q * p);
    }
    if (a->kind == PY_FLOAT) {
        double v = ((PyFloat *)a)->value;
        if (!have_nd) {
            double mag = v < 0 ? -v : v;
            if (mag >= 9223372036854775808.0) return bm_error("OverflowError", 13);
            return py_int_new((int64_t)bi_round_half_even(v));
        }
        int64_t k = nd < 0 ? -nd : nd;
        if (k > 22) k = 22;                 /* past double precision: no-op */
        if (nd >= 0) {
            /* round(2.675, 2) is 2.67, not 2.68: the nearest double to 2.675 is
             * 2.674999999999999822, so rounding the *value* to two decimals
             * goes down. Scaling in binary (v * 100 = 267.49999999999994,
             * +0.5, truncate) landed on 268 and printed 2.68 — CPython rounds
             * the decimal digits of the true double instead. Rendering with
             * fmt_float_prec() gives those digits; parse them back. */
            double mag = v < 0 ? -v : v;
            if (mag < 1.0e15) {
                char rbuf[48];
                int rn = fmt_float_prec(rbuf, v, (int)k);
                double rv = 0.0;
                if (rn > 0 &&
                    parse_float_str((const uint8_t *)rbuf, (uint16_t)rn, &rv) == 0)
                    return py_float_new(rv);
            }
        }
        double scale = 1.0;
        for (int64_t j = 0; j < k; j++) scale *= 10.0;
        double s = (nd < 0) ? v / scale : v * scale;
        s = bi_round_half_even(s);
        return py_float_new((nd < 0) ? s * scale : s / scale);
    }
    return bm_error("TypeError", 9);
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
        /* The class the exception actually is: `type(e)` used to answer the
         * literal string "Exception" for a KeyError, a ValueError and
         * everything else. */
        case PY_EXCEPTION: {
            PyException *ex = (PyException *)a;
            if (ex->cls && ex->cls->name) return (PyObject *)ex->cls->name;
            return py_str_new((const uint8_t *)"Exception", 9);
        }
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
    PyObject *a = ((PyObject **)args)[0];
    if (!a) return py_str_new((const uint8_t *)"None", 4);
    uint8_t buf[384];
    ReprBuf b;
    b.buf = buf; b.cap = sizeof(buf); b.len = 0;
    rs_obj(sink_buf, &b, a, 0, 1);
    return py_str_new(buf, (uint16_t)b.len);
}

static PyObject *bi_input(PyObject *args, uint16_t nargs) {
    (void)nargs;
    return py_str_new((const uint8_t *)"", 0); /* no input support */
}

/* -------------------------------------------------------------------------
 * sorted / enumerate / zip / map / filter / reversed / all / any / callable
 *
 * stdlib/builtins.rs has listed every one of these names since the first
 * commit, but builtin_table below never registered them, so any script that
 * used one died on the first call:
 *
 *     uncaught NameError: name 'sorted' is not defined
 *
 * The Rust name table and the C implementation had simply drifted apart.
 *
 * The VM has no lazy iterator object (range() is already a tuple for the same
 * reason), so these hand back a list. That keeps every form the scripts use
 * working: `list(enumerate(x))`, `for i, v in enumerate(x)`,
 * `dict(zip(keys, vals))`, `"".join(sorted(words))`.
 * ------------------------------------------------------------------------- */

/* Ordering family of an object, or -1 when this VM has no ordering for it.
 * py_cmp() answers -1 for every pair it does not understand, i.e. it claims
 * "a < b"; a sort that trusted it would hand the input back in its original
 * order with nothing to show for it. So sorted() checks the family first and
 * refuses a mixed list loudly. */
static int bi_sort_family(PyObject *o) {
    if (!o) return -1;
    if (o->kind == PY_INT || o->kind == PY_FLOAT || o->kind == PY_BOOL) return 0;
    if (o->kind == PY_STR)   return 1;
    if (o->kind == PY_TUPLE) return 2;
    if (o->kind == PY_LIST)  return 3;
    return -1;
}

/* Stable insertion sort over `n` pointers. CPython's sorted() is stable, so
 * two equal elements must keep their input order. The arena caps a list at a
 * few thousand entries, where the O(n^2) worst case is still trivial, and
 * insertion sort keeps the value array and the precomputed key array in step
 * without a second scratch buffer. */
static void bi_sort_stable(PyObject **v, PyObject **keys, uint16_t n, int reverse) {
    for (uint16_t i = 1; i < n; i++) {
        PyObject *vi = v[i];
        PyObject *ki = keys ? keys[i] : 0;
        uint16_t j = i;
        while (j > 0) {
            PyObject *left = keys ? keys[j - 1] : v[j - 1];
            int c = py_cmp(left, keys ? ki : vi);
            /* reverse flips only the direction of the move, so equal elements
             * are still never shuffled past one another. */
            if (reverse ? (c >= 0) : (c <= 0)) break;
            v[j] = v[j - 1];
            if (keys) keys[j] = keys[j - 1];
            j--;
        }
        v[j] = vi;
        if (keys) keys[j] = ki;
    }
}

/* sorted(iterable, *, key=None, reverse=False). Split out of bi_sorted so the
 * keyword path in py_call_kw can hand it the names/values it needs. */
static PyObject *bi_sorted_impl(PyObject **args, uint16_t nargs,
                                PyObject **names, PyObject **vals, uint16_t nkw) {
    if (nargs < 1) return bm_error("TypeError", 9);
    PyObject *keyfn = 0;
    int reverse = 0;
    for (uint16_t i = 0; i < nkw; i++) {
        PyStr *nm = names ? (PyStr *)names[i] : 0;
        if (!nm || nm->ob.kind != PY_STR) return bm_error("TypeError", 9);
        if (nm->len == 3 && !memcmp(nm->data, "key", 3)) {
            keyfn = vals[i];
            if (keyfn && keyfn->kind == PY_NONE) keyfn = 0;
        } else if (nm->len == 7 && !memcmp(nm->data, "reverse", 7)) {
            /* A non-bool reverse is a truthiness test, like CPython. */
            if (!vals[i]) return bm_error("TypeError", 9);
            reverse = py_is_truthy(vals[i]);
        } else {
            return bm_error("TypeError", 9);   /* unknown keyword */
        }
    }

    PyList *src = bi_materialize(args[0]);
    if (!src) return bm_error("TypeError", 9);
    uint16_t n = src->len;
    PyObject **v = 0;
    PyObject **keys = 0;
    if (n) {
        v = (PyObject **)py_arena_alloc((uint32_t)n * 8, 8);
        if (!v) return bm_error("MemoryError", 11);
        for (uint16_t i = 0; i < n; i++) v[i] = src->items[i];
        if (keyfn) {
            /* The key is computed once per element, like CPython; a key that
             * is recomputed during comparisons would call user code a
             * different number of times than the reference implementation. */
            keys = (PyObject **)py_arena_alloc((uint32_t)n * 8, 8);
            if (!keys) return bm_error("MemoryError", 11);
            for (uint16_t i = 0; i < n; i++) {
                PyObject *argv[1];
                argv[0] = v[i];
                PyObject *k = py_call(keyfn, argv, 1);
                if (!k) return 0;                /* exception already pending */
                keys[i] = k;
            }
        }
    }
    if (n > 1) {
        PyObject **probe = keys ? keys : v;
        int fam = bi_sort_family(probe[0]);
        if (fam < 0) return bm_error("TypeError", 9);
        for (uint16_t i = 1; i < n; i++)
            if (bi_sort_family(probe[i]) != fam) return bm_error("TypeError", 9);
    }
    bi_sort_stable(v, keys, n, reverse);
    PyObject *out = py_list_new();
    if (!out) return bm_error("MemoryError", 11);
    for (uint16_t i = 0; i < n; i++)
        if (py_list_append((PyList *)out, v[i]) < 0) return bm_error("MemoryError", 11);
    return out;
}

static PyObject *bi_sorted(PyObject *args, uint16_t nargs) {
    return bi_sorted_impl((PyObject **)args, nargs, 0, 0, 0);
}

/* enumerate(iterable, start=0) -> [(start, v0), (start+1, v1), ...] */
static PyObject *bi_enumerate(PyObject *args, uint16_t nargs) {
    if (nargs < 1) return bm_error("TypeError", 9);
    PyList *src = bi_materialize(((PyObject **)args)[0]);
    if (!src) return bm_error("TypeError", 9);
    int64_t start = 0;
    if (nargs >= 2 && !bm_int(((PyObject **)args)[1], &start)) return bm_error("TypeError", 9);
    PyObject *out = py_list_new();
    if (!out) return bm_error("MemoryError", 11);
    for (uint16_t i = 0; i < src->len; i++) {
        PyObject *pair[2];
        pair[0] = py_int_new(start + (int64_t)i);
        pair[1] = src->items[i];
        if (!pair[0]) return bm_error("MemoryError", 11);
        PyObject *t = py_tuple_new(pair, 2);
        if (!t) return bm_error("MemoryError", 11);
        if (py_list_append((PyList *)out, t) < 0) return bm_error("MemoryError", 11);
    }
    return out;
}

/* zip(*iterables) -> [(a0, b0, ...), ...], truncated to the shortest input.
 * Reads every argument once into a list so the tuple rows can be built from a
 * single scratch array that py_tuple_new() copies out of. */
static PyObject *bi_zip(PyObject *args, uint16_t nargs) {
    PyObject *out = py_list_new();
    if (!out) return bm_error("MemoryError", 11);
    if (nargs == 0) return out;                 /* zip() is empty, like CPython */
    PyList **cols = (PyList **)py_arena_alloc((uint32_t)nargs * sizeof(PyList *), 8);
    if (!cols) return bm_error("MemoryError", 11);
    uint16_t shortest = 0xFFFF;
    for (uint16_t i = 0; i < nargs; i++) {
        cols[i] = bi_materialize(((PyObject **)args)[i]);
        if (!cols[i]) return bm_error("TypeError", 9);
        if (cols[i]->len < shortest) shortest = cols[i]->len;
    }
    PyObject **row = (PyObject **)py_arena_alloc((uint32_t)nargs * 8, 8);
    if (!row) return bm_error("MemoryError", 11);
    for (uint16_t r = 0; r < shortest; r++) {
        for (uint16_t i = 0; i < nargs; i++) row[i] = cols[i]->items[r];
        PyObject *t = py_tuple_new(row, nargs);
        if (!t) return bm_error("MemoryError", 11);
        if (py_list_append((PyList *)out, t) < 0) return bm_error("MemoryError", 11);
    }
    return out;
}

/* for i in range(n) over two parallel column arrays: how many rows a
 * map()/filter() walk has, and how many columns it must read per row. */
static PyList **bi_columns(PyObject **args, uint16_t nargs, uint16_t first,
                           uint16_t *ncols_out, uint16_t *nrows_out) {
    uint16_t ncols = (uint16_t)(nargs - first);
    PyList **cols = (PyList **)py_arena_alloc((uint32_t)(ncols ? ncols : 1) * sizeof(PyList *), 8);
    if (!cols) return 0;
    uint16_t shortest = 0xFFFF;
    for (uint16_t i = 0; i < ncols; i++) {
        cols[i] = bi_materialize(args[first + i]);
        if (!cols[i]) return 0;
        if (cols[i]->len < shortest) shortest = cols[i]->len;
    }
    *ncols_out = ncols;
    *nrows_out = ncols ? shortest : 0;
    return cols;
}

/* map(fn, *iterables) -> [fn(a0, b0, ...), ...], truncated to the shortest */
static PyObject *bi_map(PyObject *args, uint16_t nargs) {
    if (nargs < 1) return bm_error("TypeError", 9);
    PyObject *fn = ((PyObject **)args)[0];
    PyObject *out = py_list_new();
    if (!out) return bm_error("MemoryError", 11);
    if (nargs == 1) return out;                 /* map(fn) yields nothing */
    uint16_t ncols = 0, nrows = 0;
    PyList **cols = bi_columns((PyObject **)args, nargs, 1, &ncols, &nrows);
    if (!cols) return bm_error("TypeError", 9);
    PyObject **argv = (PyObject **)py_arena_alloc((uint32_t)ncols * 8, 8);
    if (!argv) return bm_error("MemoryError", 11);
    for (uint16_t r = 0; r < nrows; r++) {
        for (uint16_t i = 0; i < ncols; i++) argv[i] = cols[i]->items[r];
        PyObject *v = py_call(fn, argv, ncols);
        if (!v) return 0;                       /* exception already pending */
        if (py_list_append((PyList *)out, v) < 0) return bm_error("MemoryError", 11);
    }
    return out;
}

/* filter(fn, iterable) -> the elements fn(e) is truthy for. fn may be None,
 * which keeps the truthy elements themselves (CPython's `filter(None, x)`). */
static PyObject *bi_filter(PyObject *args, uint16_t nargs) {
    if (nargs < 2) return bm_error("TypeError", 9);
    PyObject *fn = ((PyObject **)args)[0];
    if (fn && fn->kind == PY_NONE) fn = 0;
    PyList *src = bi_materialize(((PyObject **)args)[1]);
    if (!src) return bm_error("TypeError", 9);
    PyObject *out = py_list_new();
    if (!out) return bm_error("MemoryError", 11);
    for (uint16_t i = 0; i < src->len; i++) {
        int keep;
        if (!fn) {
            keep = py_is_truthy(src->items[i]);
        } else {
            PyObject *argv[1];
            argv[0] = src->items[i];
            PyObject *v = py_call(fn, argv, 1);
            if (!v) return 0;                   /* exception already pending */
            keep = py_is_truthy(v);
        }
        if (keep && py_list_append((PyList *)out, src->items[i]) < 0)
            return bm_error("MemoryError", 11);
    }
    return out;
}

/* reversed(seq) -> the elements back to front. There is no __reversed__ and no
 * reversed iterator here, so only the sequence types qualify; a set or a dict
 * has no order to reverse and CPython refuses too, rather than inventing one. */
static PyObject *bi_reversed(PyObject *args, uint16_t nargs) {
    if (nargs < 1) return bm_error("TypeError", 9);
    PyObject *a = ((PyObject **)args)[0];
    if (!a) return bm_error("TypeError", 9);
    if (a->kind == PY_SET || a->kind == PY_DICT) return bm_error("TypeError", 9);
    PyList *src = bi_materialize(a);
    if (!src) return bm_error("TypeError", 9);
    PyObject *out = py_list_new();
    if (!out) return bm_error("MemoryError", 11);
    for (uint16_t i = src->len; i > 0; i--)
        if (py_list_append((PyList *)out, src->items[i - 1]) < 0)
            return bm_error("MemoryError", 11);
    return out;
}

static PyObject *bi_all(PyObject *args, uint16_t nargs) {
    if (nargs < 1) return bm_error("TypeError", 9);
    PyObject *it = py_iter_new(((PyObject **)args)[0]);
    if (!it) return bm_error("TypeError", 9);
    PyObject *v;
    while ((v = py_iter_next(it)) != 0)
        if (!py_is_truthy(v)) return py_false();
    return py_true();
}

static PyObject *bi_any(PyObject *args, uint16_t nargs) {
    if (nargs < 1) return bm_error("TypeError", 9);
    PyObject *it = py_iter_new(((PyObject **)args)[0]);
    if (!it) return bm_error("TypeError", 9);
    PyObject *v;
    while ((v = py_iter_next(it)) != 0)
        if (py_is_truthy(v)) return py_true();
    return py_false();
}

/* callable(obj): functions, builtins, classes, bound methods, and instances
 * whose class defines __call__. */
static PyObject *bi_callable(PyObject *args, uint16_t nargs) {
    if (nargs < 1) return bm_error("TypeError", 9);
    PyObject *o = ((PyObject **)args)[0];
    if (!o) return py_false();
    switch (o->kind) {
    case PY_FUNCTION:
    case PY_BUILTIN_FN:
    case PY_CLASS:
    case PY_BOUND_METHOD:
        return py_true();
    case PY_INSTANCE: {
        PyStr *name = (PyStr *)py_str_new((const uint8_t *)"__call__", 8);
        return py_bool_new(py_get_attr(o, name) != 0);
    }
    default:
        return py_false();
    }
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
    {"sorted",    bi_sorted},
    {"enumerate", bi_enumerate},
    {"zip",       bi_zip},
    {"map",       bi_map},
    {"filter",    bi_filter},
    {"reversed",  bi_reversed},
    {"all",       bi_all},
    {"any",       bi_any},
    {"callable",  bi_callable},
    {"pow",       bi_pow},
    {"divmod",    bi_divmod},
    {0, 0}
};

/* -------------------------------------------------------------------------
 * py_call — dispatch to PyBuiltin (C function) or PyFunction (new frame)
 * ------------------------------------------------------------------------- */

/* Is this class (or one of its bases) an exception type? Builtin exception
 * classes carry a `__exception__` marker attribute; user classes inherit it
 * through the base chain, so `class MyError(Exception)` behaves the same. */
static int class_is_exception(PyClass *c) {
    PyObject *p = (PyObject *)c;
    PyStr *mark = (PyStr *)py_str_new((const uint8_t *)"__exception__", 13);
    for (int guard = 0; guard < 32 && p; guard++) {
        if (p->kind != PY_CLASS) break;
        PyClass *pc = (PyClass *)p;
        if (py_dict_get(pc->attrs, (PyObject *)mark)) return 1;
        p = pc->base;
    }
    return 0;
}

/* Look `name` up on a class and its bases. Methods are ordinary entries of the
 * class dict — OP_BUILD_CLASS copies them out of the class body namespace. */
static PyObject *class_lookup(PyClass *c, PyStr *name) {
    PyObject *p = (PyObject *)c;
    for (int guard = 0; guard < 32 && p; guard++) {
        if (p->kind != PY_CLASS) break;
        PyObject *v = py_dict_get(((PyClass *)p)->attrs, (PyObject *)name);
        if (v) return v;
        p = ((PyClass *)p)->base;
    }
    return 0;
}

/* `C(1, 2)` builds an instance and then runs `__init__` with that instance as
 * `self`. Instantiating without it left every attribute unset: `p = Point(1, 2)`
 * produced an empty object and `p.x` raised AttributeError. */
static PyObject *class_instantiate(PyClass *c, PyObject **args, uint16_t nargs,
                                   PyObject **names, PyObject **vals, uint16_t nkw) {
    PyObject *inst = py_instance_new(c);
    if (!inst) return 0;
    PyStr *init_name = (PyStr *)py_str_new((const uint8_t *)"__init__", 8);
    PyObject *init = class_lookup(c, init_name);
    if (!init) {
        if (nargs || nkw) return call_type_error();
        return inst;
    }
    if (init->kind != PY_FUNCTION) return call_type_error();
    PyObject **argv = (PyObject **)py_arena_alloc(
        (uint32_t)((nargs + 1) * sizeof(PyObject *)), 8);
    if (!argv) return call_type_error();
    argv[0] = inst;
    for (uint16_t i = 0; i < nargs; i++) argv[i + 1] = args[i];
    PyObject *r = call_user_function((PyFunction *)init, argv, (uint16_t)(nargs + 1),
                                     names, vals, nkw);
    if (!r && g_last_exception) return 0;
    return inst;
}

/* -------------------------------------------------------------------------
 * Binding a call to a user function frame
 *
 * One place now decides how many values a signature accepts. Before this the
 * only rule was `nargs != callee->nargs`, so a signature with `*args` or
 * `**kwargs` could never be called with the extra values they exist to
 * collect: `def f(*args): print(len(args))` was compiled with nargs = 0 and
 * every `f(1, 2)` raised TypeError.
 *   - params 0..nargs-1 take the positional values, in order
 *   - the rest of the positionals are packed into a tuple when the signature
 *     has `*args`, otherwise the call is a TypeError
 *   - a keyword that names a parameter fills it (a second value for the same
 *     parameter, or a value for one already filled positionally, is a
 *     TypeError); every other keyword goes into the `**kwargs` dict, and
 *     without `**kwargs` an unknown name is a TypeError
 * ------------------------------------------------------------------------- */
static PyObject *call_user_function(PyFunction *fn, PyObject **args, uint16_t nargs,
                                    PyObject **names, PyObject **vals, uint16_t nkw) {
    PyCode *callee = (PyCode *)fn->code;
    if (!callee || callee->ob.kind != PY_CODE) { g_last_exception = 0; return py_none(); }
    uint16_t np = callee->nargs;
    int has_var = callee->vararg != 0xFFFF;
    int has_kw  = callee->kwarg != 0xFFFF;
    if (np > PY_LOCAL_SIZE) return call_type_error();
    if (nargs > np && !has_var) return call_type_error();        /* too many */
    if (has_var && callee->vararg >= PY_LOCAL_SIZE) return call_type_error();
    if (has_kw  && callee->kwarg  >= PY_LOCAL_SIZE) return call_type_error();

    PyObject **vn = code_get_varnames(callee);
    /* Validate every keyword before a frame exists, so a bad call leaves no
     * half-bound locals behind. */
    uint32_t filled = 0;
    for (uint16_t i = 0; i < nargs && i < np; i++) filled |= (uint32_t)1u << i;
    for (uint16_t k = 0; k < nkw; k++) {
        if (!names[k]) return call_type_error();
        int slot = -1;
        for (uint16_t i = 0; i < np; i++) {
            if (vn[i] && py_eq(names[k], vn[i])) { slot = (int)i; break; }
        }
        if (slot < 0) {
            /* No parameter by that name: it belongs to `**kwargs` if the
             * signature has one, otherwise the call is wrong. */
            if (!has_kw) return call_type_error();
            continue;
        }
        if (filled & ((uint32_t)1u << (uint16_t)slot)) return call_type_error();
        filled |= (uint32_t)1u << (uint16_t)slot;
    }
    /* Default values belong to the trailing parameters: entry i of
     * fn->defaults is the default of parameter (np - ndef) + i. A parameter
     * before that boundary has no default and must be supplied. */
    uint16_t ndef = 0;
    PyObject **dflt = 0;
    if (fn->defaults && fn->defaults->kind == PY_TUPLE) {
        ndef = ((PyTuple *)fn->defaults)->len;
        dflt = ((PyTuple *)fn->defaults)->items;
        if (ndef > np) ndef = np;
    }
    uint16_t first_default = (uint16_t)(np - ndef);
    /* Every parameter needs a value, either from the call or from its default:
     * `def f(a, b=2)` accepts `f(1)` and rejects `f()`. */
    for (uint16_t i = 0; i < np; i++) {
        if (!(filled & ((uint32_t)1u << i)) && i < first_default) return call_type_error();
    }

    PyFrame *f = vm_make_frame(callee, fn->globals, g_default_builtins);
    if (!f) return 0;
    f->closure = fn->closure;   /* cells taken from the defining frame, if any */
    for (uint16_t k = 0; k < nkw; k++) {
        for (uint16_t i = 0; i < np; i++) {
            if (vn[i] && py_eq(names[k], vn[i])) { f->locals[i] = vals[k]; break; }
        }
    }
    /* Positional values after the keywords so a duplicate would be caught by
     * the `filled` check above rather than silently overwriting. */
    for (uint16_t i = 0; i < nargs && i < np; i++) f->locals[i] = args[i];
    for (uint16_t i = 0; i < np; i++) {
        if (!(filled & ((uint32_t)1u << i))) f->locals[i] = dflt[i - first_default];
    }
    if (has_var) {
        uint16_t extra = (uint16_t)(nargs > np ? nargs - np : 0);
        PyObject *t = py_tuple_new(extra ? args + np : 0, extra);
        if (!t) { g_frame_top--; return call_type_error(); }
        f->locals[callee->vararg] = t;
    }
    if (has_kw) {
        PyDict *d = (PyDict *)py_dict_new();
        if (!d) { g_frame_top--; return call_type_error(); }
        for (uint16_t k = 0; k < nkw; k++) {
            int known = 0;
            for (uint16_t i = 0; i < np; i++) {
                if (vn[i] && py_eq(names[k], vn[i])) { known = 1; break; }
            }
            if (!known) py_dict_set(d, names[k], vals[k]);
        }
        f->locals[callee->kwarg] = (PyObject *)d;
    }
    /* A parameter that a nested def captures was bound into locals[] above;
     * move it into its cell before any bytecode runs. */
    vm_frame_cells_bind(f);
    g_call_result = 0;
    (void)py_vm_run_frame(f);
    g_frame_top--;
    if (f->exc) { g_last_exception = f->exc; g_call_result = 0; return 0; }
    PyObject *ret = g_call_result ? g_call_result : py_none();
    g_call_result = 0;
    return ret;
}

/* -------------------------------------------------------------------------
 * Builtin methods of list / dict / str / set
 *
 * `lst.append(x)`, `d.get(k)`, `s.split(',')` all used to compile, run and do
 * nothing at all: py_get_attr() answered nothing for a container receiver, the
 * call got a NULL function and py_call() turned that into None. A mutation that
 * silently does not happen is worse than an error, so every method below either
 * performs the operation or raises the exception CPython would.
 * ------------------------------------------------------------------------- */

/* Raise a builtin exception with no message. The VM has no traceback text yet,
 * so the class alone is what a handler can decide on. */
static PyObject *bm_error(const char *name, uint16_t len) {
    PyObject *cls = py_dict_get((PyDict *)g_default_builtins,
                                (PyObject *)py_str_new((const uint8_t *)name, len));
    g_last_exception = cls ? py_exception_new((PyClass *)cls, py_tuple_new(0, 0)) : 0;
    return 0;
}

/* Integer argument, accepting bool (which carries no PyInt payload). */
static int bm_int(PyObject *o, int64_t *out) {
    if (!o) return 0;
    if (o->kind == PY_INT) { *out = ((PyInt *)o)->value; return 1; }
    if (o->kind == PY_BOOL) { *out = (o == py_true()) ? 1 : 0; return 1; }
    return 0;
}

static PyObject *bm_str_slice(const PyStr *s, uint32_t off, uint32_t len) {
    if (off > s->len) { off = s->len; len = 0; }
    if (off + len > (uint32_t)s->len) len = (uint32_t)s->len - off;
    return py_str_new(s->data + off, (uint16_t)len);
}

static int bm_is_space(uint8_t c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
}

/* ------------------------------------------------------------------ slice
 *
 * CPython's `slice.indices(len)`, kept in one place because three container
 * kinds share it. Every bound is clamped the way Python clamps it: a negative
 * bound counts from the end, an out-of-range positive one saturates, and a
 * negative step reverses the roles (the default start is the last element and
 * the default stop is "before the first"). A step of zero is ValueError, not
 * an infinite loop. Returns -1 for that case, 0 otherwise. */
static int vm_slice_bounds(int64_t n, int has_lo, int64_t lo,
                           int has_hi, int64_t hi,
                           int has_st, int64_t st,
                           int64_t *start, int64_t *stop, int64_t *stride) {
    if (!has_st) st = 1;
    if (st == 0) return -1;
    if (st > 0) {
        int64_t a = has_lo ? (lo < 0 ? lo + n : lo) : 0;
        int64_t b = has_hi ? (hi < 0 ? hi + n : hi) : n;
        if (a < 0) a = 0;
        if (a > n) a = n;
        if (b < 0) b = 0;
        if (b > n) b = n;
        *start = a;
        *stop = b;
    } else {
        int64_t a = has_lo ? (lo < 0 ? lo + n : lo) : n - 1;
        int64_t b = has_hi ? (hi < 0 ? hi + n : hi) : -1;
        if (a < -1) a = -1;
        if (a > n - 1) a = n - 1;
        if (b < -1) b = -1;
        if (b > n - 1) b = n - 1;
        *start = a;
        *stop = b;
    }
    *stride = st;
    return 0;
}

/* How many elements a bounds triple selects (0 when the direction is empty). */
static int64_t vm_slice_count(int64_t start, int64_t stop, int64_t step) {
    if (step > 0) {
        if (start >= stop) return 0;
        return (stop - start + step - 1) / step;
    }
    if (start <= stop) return 0;
    return (start - stop + (-step) - 1) / (-step);
}

/* `x[a:b:c]` over a str / list / tuple. `mask` says which of the three parts
 * the compiler pushed (bit 0 lower, bit 1 upper, bit 2 step); the others keep
 * Python's default for the step's direction. Anything else is TypeError, and
 * a step of zero is ValueError — the two errors CPython raises here. */
static PyObject *vm_slice_apply(PyObject *obj, uint16_t mask, PyObject **parts) {
    int64_t lo = 0, hi = 0, st = 0;
    int has_lo = (mask & 1u) != 0, has_hi = (mask & 2u) != 0, has_st = (mask & 4u) != 0;
    int64_t n;
    int64_t start, stop, stride, count, idx, k;
    uint16_t p = 0;

    if (!obj) return 0;
    if (obj->kind != PY_STR && obj->kind != PY_LIST && obj->kind != PY_TUPLE) {
        return bm_error("TypeError", 9);
    }
    if (has_lo && !bm_int(parts[p++], &lo)) return bm_error("TypeError", 9);
    if (has_hi && !bm_int(parts[p++], &hi)) return bm_error("TypeError", 9);
    if (has_st && !bm_int(parts[p++], &st)) return bm_error("TypeError", 9);

    if (obj->kind == PY_STR)            n = ((PyStr *)obj)->len;
    else if (obj->kind == PY_LIST)      n = ((PyList *)obj)->len;
    else                                n = ((PyTuple *)obj)->len;

    if (vm_slice_bounds(n, has_lo, lo, has_hi, hi, has_st, st,
                        &start, &stop, &stride) != 0) {
        return bm_error("ValueError", 10);
    }
    count = vm_slice_count(start, stop, stride);

    if (obj->kind == PY_STR) {
        PyStr *s = (PyStr *)obj;
        uint8_t *buf = (uint8_t *)py_arena_alloc((uint32_t)count + 1u, 1);
        if (!buf) return 0;
        idx = start;
        for (k = 0; k < count; k++, idx += stride) {
            buf[k] = s->data[idx];
        }
        return py_str_new(buf, (uint16_t)count);
    }
    if (obj->kind == PY_LIST) {
        PyList *src = (PyList *)obj;
        PyList *out = (PyList *)py_list_new();
        if (!out) return 0;
        idx = start;
        for (k = 0; k < count; k++, idx += stride) {
            if (py_list_append(out, src->items[idx]) < 0) return 0;
        }
        return (PyObject *)out;
    }
    {
        PyTuple *src = (PyTuple *)obj;
        PyObject **items = (PyObject **)py_arena_alloc(
            (uint32_t)(count > 0 ? count : 1) * (uint32_t)sizeof(PyObject *),
            (uint32_t)sizeof(void *));
        if (!items) return 0;
        idx = start;
        for (k = 0; k < count; k++, idx += stride) {
            items[k] = src->items[idx];
        }
        return py_tuple_new(items, (uint16_t)count);
    }
}

static int bm_in_charset(const uint8_t *set, uint16_t setlen, uint8_t c) {
    for (uint16_t i = 0; i < setlen; i++) {
        if (set[i] == c) return 1;
    }
    return 0;
}

/* ------------------------------------------------------------------ list */

static PyObject *bm_list_call(uint16_t meth, PyList *l, PyObject **args, uint16_t n) {
    switch (meth) {
    case PYBM_LIST_APPEND:
        if (n != 1) return bm_error("TypeError", 9);
        if (py_list_append(l, args[0]) < 0) return bm_error("MemoryError", 11);
        return py_none();

    case PYBM_LIST_EXTEND: {
        if (n != 1) return bm_error("TypeError", 9);
        PyObject *it = py_iter_new(args[0]);
        if (!it) return bm_error("TypeError", 9);
        PyObject *v;
        while ((v = py_iter_next(it)) != 0) {
            if (py_list_append(l, v) < 0) return bm_error("MemoryError", 11);
        }
        return py_none();
    }

    case PYBM_LIST_INSERT: {
        int64_t idx;
        if (n != 2) return bm_error("TypeError", 9);
        if (!bm_int(args[0], &idx)) return bm_error("TypeError", 9);
        int64_t len = (int64_t)l->len;
        if (idx < 0) { idx += len; if (idx < 0) idx = 0; }
        if (idx > len) idx = len;
        if (py_list_append(l, py_none()) < 0) return bm_error("MemoryError", 11);
        for (int64_t i = (int64_t)l->len - 1; i > idx; i--) l->items[i] = l->items[i - 1];
        l->items[idx] = args[1];
        return py_none();
    }

    case PYBM_LIST_POP: {
        int64_t idx;
        if (n > 1) return bm_error("TypeError", 9);
        idx = (int64_t)l->len - 1;
        if (n == 1) {
            if (!bm_int(args[0], &idx)) return bm_error("TypeError", 9);
            if (idx < 0) idx += (int64_t)l->len;
        }
        if (idx < 0 || idx >= (int64_t)l->len) return bm_error("IndexError", 10);
        PyObject *v = l->items[idx];
        for (uint16_t i = (uint16_t)idx; (uint32_t)i + 1 < l->len; i++) l->items[i] = l->items[i + 1];
        l->len--;
        return v;
    }

    case PYBM_LIST_REMOVE:
        if (n != 1) return bm_error("TypeError", 9);
        for (uint16_t i = 0; i < l->len; i++) {
            if (py_eq(l->items[i], args[0])) {
                for (uint16_t j = i; (uint32_t)j + 1 < l->len; j++) l->items[j] = l->items[j + 1];
                l->len--;
                return py_none();
            }
        }
        return bm_error("ValueError", 10);

    case PYBM_LIST_CLEAR:
        if (n != 0) return bm_error("TypeError", 9);
        l->len = 0;
        return py_none();

    case PYBM_LIST_INDEX:
        if (n != 1) return bm_error("TypeError", 9);
        for (uint16_t i = 0; i < l->len; i++) {
            if (py_eq(l->items[i], args[0])) return py_int_new((int64_t)i);
        }
        return bm_error("ValueError", 10);

    case PYBM_LIST_COUNT: {
        if (n != 1) return bm_error("TypeError", 9);
        int64_t c = 0;
        for (uint16_t i = 0; i < l->len; i++) {
            if (py_eq(l->items[i], args[0])) c++;
        }
        return py_int_new(c);
    }

    case PYBM_LIST_REVERSE:
        if (n != 0) return bm_error("TypeError", 9);
        for (uint16_t i = 0, j = (uint16_t)(l->len ? l->len - 1 : 0); i < j; i++, j--) {
            PyObject *t = l->items[i];
            l->items[i] = l->items[j];
            l->items[j] = t;
        }
        return py_none();

    case PYBM_LIST_COPY: {
        if (n != 0) return bm_error("TypeError", 9);
        PyObject *out = py_list_new();
        for (uint16_t i = 0; i < l->len; i++) {
            if (py_list_append((PyList *)out, l->items[i]) < 0) return bm_error("MemoryError", 11);
        }
        return out;
    }
    }
    return bm_error("TypeError", 9);
}

/* list.sort() — insertion sort, so equal keys keep their relative order like
 * CPython's stable sort. Elements are compared with py_cmp(). With `key=` the
 * images are computed once up front and the element array rides along, so
 * `l.sort(key=len)` orders by length but leaves the elements themselves. */
static PyObject *bm_list_sort_key(PyList *l, PyObject *keyfn, int reverse) {
    uint16_t n = l->len;
    if (keyfn && n > 1) {
        PyObject **keys = (PyObject **)py_arena_alloc((uint32_t)n * 8, 8);
        if (!keys) return bm_error("MemoryError", 11);
        for (uint16_t i = 0; i < n; i++) {
            PyObject *kargv[1];
            kargv[0] = l->items[i];
            keys[i] = py_call(keyfn, kargv, 1);
            if (!keys[i]) return 0;         /* exception already pending */
        }
        for (uint16_t i = 1; i < n; i++) {
            PyObject *cur = l->items[i];
            PyObject *ck = keys[i];
            int32_t j = (int32_t)i - 1;
            while (j >= 0) {
                int c = py_cmp(keys[j], ck);
                if (reverse) c = -c;
                if (c <= 0) break;
                l->items[j + 1] = l->items[j];
                keys[j + 1] = keys[j];
                j--;
            }
            l->items[j + 1] = cur;
            keys[j + 1] = ck;
        }
        return py_none();
    }
    for (uint16_t i = 1; i < n; i++) {
        PyObject *cur = l->items[i];
        int32_t j = (int32_t)i - 1;
        while (j >= 0) {
            int c = py_cmp(l->items[j], cur);
            if (reverse) c = -c;
            if (c <= 0) break;
            l->items[j + 1] = l->items[j];
            j--;
        }
        l->items[j + 1] = cur;
    }
    return py_none();
}

static PyObject *bm_list_sort(PyList *l, int reverse) {
    return bm_list_sort_key(l, 0, reverse);
}

/* ------------------------------------------------------------------ dict */

static PyObject *bm_dict_call(uint16_t meth, PyDict *d, PyObject **args, uint16_t n) {
    switch (meth) {
    case PYBM_DICT_GET:
        if (n < 1 || n > 2) return bm_error("TypeError", 9);
        {
            PyObject *v = py_dict_get(d, args[0]);
            if (v) return v;
            return (n == 2) ? args[1] : py_none();
        }

    case PYBM_DICT_KEYS:
    case PYBM_DICT_VALUES:
    case PYBM_DICT_ITEMS: {
        if (n != 0) return bm_error("TypeError", 9);
        PyObject *out = py_list_new();
        uint16_t cnt = py_dict_len(d);
        for (uint16_t i = 0; i < cnt; i++) {
            PyObject *k = py_dict_key_at(d, i);
            if (!k) continue;
            PyObject *item = k;
            if (meth != PYBM_DICT_KEYS) {
                PyObject *v = py_dict_get(d, k);
                if (meth == PYBM_DICT_VALUES) {
                    item = v;
                } else {
                    PyObject *pair[2];
                    pair[0] = k;
                    pair[1] = v;
                    item = py_tuple_new(pair, 2);
                }
            }
            if (py_list_append((PyList *)out, item) < 0) return bm_error("MemoryError", 11);
        }
        return out;
    }

    case PYBM_DICT_POP:
        if (n < 1 || n > 2) return bm_error("TypeError", 9);
        {
            PyObject *v = py_dict_get(d, args[0]);
            if (!v) return (n == 2) ? args[1] : bm_error("KeyError", 8);
            py_dict_del(d, args[0]);
            return v;
        }

    case PYBM_DICT_SETDEFAULT:
        if (n < 1 || n > 2) return bm_error("TypeError", 9);
        {
            PyObject *v = py_dict_get(d, args[0]);
            if (v) return v;
            PyObject *dv = (n == 2) ? args[1] : py_none();
            if (py_dict_set(d, args[0], dv) < 0) return bm_error("MemoryError", 11);
            return dv;
        }

    case PYBM_DICT_UPDATE: {
        if (n != 1) return bm_error("TypeError", 9);
        PyObject *src = args[0];
        if (!src || src->kind != PY_DICT) return bm_error("TypeError", 9);
        PyDict *s = (PyDict *)src;
        uint16_t cnt = py_dict_len(s);
        for (uint16_t i = 0; i < cnt; i++) {
            PyObject *k = py_dict_key_at(s, i);
            if (k) py_dict_set(d, k, py_dict_get(s, k));
        }
        return py_none();
    }

    case PYBM_DICT_CLEAR:
        if (n != 0) return bm_error("TypeError", 9);
        py_dict_clear(d);
        return py_none();

    case PYBM_DICT_COPY: {
        if (n != 0) return bm_error("TypeError", 9);
        PyObject *out = py_dict_new();
        uint16_t cnt = py_dict_len(d);
        for (uint16_t i = 0; i < cnt; i++) {
            PyObject *k = py_dict_key_at(d, i);
            if (k) py_dict_set((PyDict *)out, k, py_dict_get(d, k));
        }
        return out;
    }
    }
    return bm_error("TypeError", 9);
}

/* ------------------------------------------------------------------- str */

static PyObject *bm_str_split(const PyStr *s, PyObject *sep, int64_t maxsplit) {
    PyObject *out = py_list_new();
    if (!sep || sep->kind == PY_NONE) {
        uint32_t i = 0;
        int64_t splits = 0;
        while (i < (uint32_t)s->len) {
            while (i < (uint32_t)s->len && bm_is_space(s->data[i])) i++;
            if (i >= (uint32_t)s->len) break;
            if (maxsplit >= 0 && splits >= maxsplit) {
                if (py_list_append((PyList *)out, bm_str_slice(s, i, (uint32_t)s->len - i)) < 0)
                    return bm_error("MemoryError", 11);
                return out;
            }
            uint32_t j = i;
            while (j < (uint32_t)s->len && !bm_is_space(s->data[j])) j++;
            if (py_list_append((PyList *)out, bm_str_slice(s, i, j - i)) < 0)
                return bm_error("MemoryError", 11);
            i = j;
            splits++;
        }
        return out;
    }
    if (sep->kind != PY_STR) return bm_error("TypeError", 9);
    {
        PyStr *sp = (PyStr *)sep;
        if (sp->len == 0) return bm_error("ValueError", 10);
        uint32_t start = 0;
        int64_t splits = 0;
        while (1) {
            if (maxsplit >= 0 && splits >= maxsplit) break;
            int found = 0;
            uint32_t p = 0;
            for (uint32_t k = start; (uint32_t)k + sp->len <= (uint32_t)s->len; k++) {
                if (memcmp(s->data + k, sp->data, sp->len) == 0) { p = k; found = 1; break; }
            }
            if (!found) break;
            if (py_list_append((PyList *)out, bm_str_slice(s, start, p - start)) < 0)
                return bm_error("MemoryError", 11);
            start = p + sp->len;
            splits++;
        }
        if (py_list_append((PyList *)out, bm_str_slice(s, start, (uint32_t)s->len - start)) < 0)
            return bm_error("MemoryError", 11);
        return out;
    }
}

static PyObject *bm_str_strip(const PyStr *s, PyObject *chars, int left, int right) {
    const uint8_t *set = 0;
    uint16_t setlen = 0;
    if (chars && chars->kind != PY_NONE) {
        if (chars->kind != PY_STR) return bm_error("TypeError", 9);
        set = ((PyStr *)chars)->data;
        setlen = ((PyStr *)chars)->len;
    }
    uint32_t b = 0, e = (uint32_t)s->len;
    if (left) {
        while (b < e && (set ? bm_in_charset(set, setlen, s->data[b]) : bm_is_space(s->data[b]))) b++;
    }
    if (right) {
        while (e > b && (set ? bm_in_charset(set, setlen, s->data[e - 1]) : bm_is_space(s->data[e - 1]))) e--;
    }
    return bm_str_slice(s, b, e - b);
}

/* mode 0 = lower, 1 = upper, 2 = title. The bytes are copied into a scratch
 * buffer first: py_str_new() hashes what it is given, so editing the PyStr in
 * place would leave a stale hash and break every dict keyed by the result. */
static PyObject *bm_str_case(const PyStr *s, int mode) {
    uint8_t *buf = (uint8_t *)py_arena_alloc((uint32_t)s->len + 1, 8);
    if (!buf) return bm_error("MemoryError", 11);
    memcpy(buf, s->data, s->len);
    int prev_word = 0;
    for (uint16_t i = 0; i < s->len; i++) {
        uint8_t c = buf[i];
        int alpha = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
        if (mode == 0) {
            if (c >= 'A' && c <= 'Z') buf[i] = (uint8_t)(c + 32);
        } else if (mode == 1) {
            if (c >= 'a' && c <= 'z') buf[i] = (uint8_t)(c - 32);
        } else if (alpha) {
            if (!prev_word) { if (c >= 'a' && c <= 'z') buf[i] = (uint8_t)(c - 32); }
            else            { if (c >= 'A' && c <= 'Z') buf[i] = (uint8_t)(c + 32); }
        }
        prev_word = alpha || (c >= '0' && c <= '9');
    }
    return py_str_new(buf, s->len);
}

static PyObject *bm_str_replace(const PyStr *s, PyObject *old, PyObject *nw, int64_t count) {
    if (!old || old->kind != PY_STR || !nw || nw->kind != PY_STR) return bm_error("TypeError", 9);
    PyStr *o = (PyStr *)old;
    PyStr *n = (PyStr *)nw;
    if (o->len == 0) {
        /* An empty needle matches between every pair of characters *and* at
         * both ends: 'ab'.replace('', '-') is '-a-b-'. This used to be a
         * ValueError, so the common "space out a string" idiom aborted. */
        int64_t occ = (int64_t)s->len + 1;
        if (count >= 0 && count < occ) occ = count;
        int64_t total = (int64_t)s->len + occ * (int64_t)n->len;
        if (total < 0 || total > 65535) return bm_error("MemoryError", 11);
        uint8_t *buf = (uint8_t *)py_arena_alloc((uint32_t)total + 1, 8);
        if (!buf) return bm_error("MemoryError", 11);
        uint32_t w = 0;
        int64_t done = 0;
        for (uint32_t r = 0; r <= (uint32_t)s->len; r++) {
            if (done < occ) {
                memcpy(buf + w, n->data, n->len);
                w += n->len;
                done++;
            }
            if (r < (uint32_t)s->len) buf[w++] = s->data[r];
        }
        return py_str_new(buf, (uint16_t)w);
    }
    if (count == 0) return py_str_new(s->data, s->len);

    uint32_t i = 0;
    int64_t occ = 0;
    while ((uint32_t)i + o->len <= (uint32_t)s->len) {
        if (count >= 0 && occ >= count) break;
        if (memcmp(s->data + i, o->data, o->len) == 0) { occ++; i += o->len; }
        else i++;
    }
    int64_t total = (int64_t)s->len + occ * ((int64_t)n->len - (int64_t)o->len);
    if (total < 0 || total > 65535) return bm_error("MemoryError", 11);
    uint8_t *buf = (uint8_t *)py_arena_alloc((uint32_t)total + 1, 8);
    if (!buf) return bm_error("MemoryError", 11);
    uint32_t r = 0, w = 0;
    int64_t done = 0;
    while (r < (uint32_t)s->len) {
        if (done < occ && (uint32_t)r + o->len <= (uint32_t)s->len &&
            memcmp(s->data + r, o->data, o->len) == 0) {
            memcpy(buf + w, n->data, n->len);
            w += n->len;
            r += o->len;
            done++;
        } else {
            buf[w++] = s->data[r++];
        }
    }
    return py_str_new(buf, (uint16_t)w);
}

/* -------------------------------------------------------------------------
 * `fmt % args` — printf-style string formatting.
 *
 * The `%` operator used to be numeric only: `'%d-%s' % (3, 'x')` raised
 * TypeError, so every printf idiom in a script aborted. The forms below cover
 * what the language actually uses: %% and %s %r %d %i %u %x %X %o %c %f, with
 * the -/0 flags, a width and a .precision. Anything else is a ValueError, the
 * same way CPython refuses an unknown conversion character.
 * ------------------------------------------------------------------------- */

static void rb_put(ReprBuf *b, const char *s, uint32_t n) {
    sink_buf(b, s, n);
}

static void rb_fill(ReprBuf *b, char ch, uint32_t n) {
    while (n--) rb_put(b, &ch, 1);
}

/* Round `ip + frac` to `prec` decimals, ties to even — the rule CPython's
 * `%f` and round() follow. The double's fraction is exact (v - ip for
 * |v| < 2^52) and has a terminating binary expansion, so "do these digits end
 * in exactly ...5?" can be answered exactly rather than by trusting the
 * scaled double: frac = num / 2^k, hence frac * 10^prec = num * 5^prec /
 * 2^(k-prec), and that ends in .5 exactly when the numerator's remainder
 * modulo 2^(k-prec) is 2^(k-prec-1). The old `frac*scale + 0.5` truncation
 * rounded halves up, so `'%.0f' % 2.5` printed 3 where CPython prints 2. */
static void frac_round_half_even(double frac, int prec, uint64_t scale,
                                 int64_t *ip, uint64_t *out) {
    *out = 0;
    if (frac <= 0.0) return;
    double scaled = frac * (double)scale;
    uint64_t d = (uint64_t)scaled;
    double rem = scaled - (double)d;
    /* No tolerance here: an exact 0.5 falls through to the exact-binary branch
     * below, which decides the case properly, while a value within 1e-12 of a
     * half was previously rounded up even when the true number was below it. */
    if (rem > 0.5) {
        if (++d >= scale) { (*ip)++; d -= scale; }
        *out = d;
        return;
    }
    if (rem < 0.5) { *out = d; return; }

    /* Near a half: decide from the exact binary value. */
    union { double d; uint64_t u; } bits;
    bits.d = frac;
    int e = (int)((bits.u >> 52) & 0x7FF);
    uint64_t num = (bits.u & ((1ULL << 52) - 1)) | (1ULL << 52);
    int k = 52 + 1023 - e;                  /* frac == num / 2^k */
    int q = k - prec;
    if (q <= 0) {                           /* scaled value is an integer */
        *out = d;
        return;
    }
    if (q > 120) { *out = d; return; }      /* way below half: round down */
    unsigned __int128 t = (unsigned __int128)num;
    for (int i = 0; i < prec; i++) t *= 5u;
    unsigned __int128 mask = ((unsigned __int128)1 << q) - 1;
    unsigned __int128 half = (unsigned __int128)1 << (q - 1);
    unsigned __int128 r = t & mask;
    if (r > half) {
        if (++d >= scale) { (*ip)++; d -= scale; }
        *out = d;
        return;
    }
    if (r < half) { *out = d; return; }
    /* An exact tie rounds to the even digit. With prec == 0 there is no
     * fraction digit at all — the digit being kept is the last digit of the
     * integer part, so `'%.0f' % 1.5` must go to 2 (odd -> up) while
     * `'%.0f' % 2.5` stays 2 (already even). Testing `d & 1` there always
     * looked even and printed 1. */
    unsigned last = (prec == 0) ? (unsigned)(*ip & 1) : (unsigned)(d & 1u);
    if (last) { if (++d >= scale) { (*ip)++; d -= scale; } }
    *out = d;
}

/* Fixed-point rendering with an explicit number of decimals: `%f` always keeps
 * six, `%.2f` keeps two, and the value is rounded (not truncated) like CPython. */
static int fmt_float_prec(char *buf, double d, int prec) {
    int n = 0;
    if (prec < 0) prec = 6;
    if (prec > 12) prec = 12;
    if (d != d) { buf[0] = 'n'; buf[1] = 'a'; buf[2] = 'n'; return 3; }
    if (d > 1.0e308 * 10.0) { buf[0] = 'i'; buf[1] = 'n'; buf[2] = 'f'; return 3; }
    if (d < -1.0e308 * 10.0) {
        buf[0] = '-'; buf[1] = 'i'; buf[2] = 'n'; buf[3] = 'f'; return 4;
    }
    int neg = d < 0;
    double v = neg ? -d : d;
    int64_t ip = (int64_t)v;
    double frac = v - (double)ip;
    uint64_t scale = 1;
    for (int i = 0; i < prec; i++) scale *= 10u;
    uint64_t f = 0;
    frac_round_half_even(frac, prec, scale, &ip, &f);
    if (neg) buf[n++] = '-';
    n += fmt_int(buf + n, ip);
    if (prec > 0) {
        buf[n++] = '.';
        char digits[13];
        for (int i = prec - 1; i >= 0; i--) { digits[i] = (char)('0' + (f % 10u)); f /= 10u; }
        for (int i = 0; i < prec; i++) buf[n++] = digits[i];
    }
    return n;
}

/* `'a %s b' % x` used to take a fresh 64 KiB buffer out of the 256 KiB object
 * arena on *every* call and never give it back, so four `%` expressions in one
 * program were enough to make a plain print() fail with MemoryError — the
 * arena was empty by the time the fourth format asked for its scratch space
 * (measured: `print('%.0f' % 0.5); print('%.0f' % 1.5); print('%.1f' % 0.25);
 * print('%.1f' % 0.35)` died with "uncaught MemoryError"). One shared scratch
 * buffer is enough: the renderer never re-enters itself (a nested `%` is
 * evaluated before its enclosing call), and the result is copied into a fresh
 * PyStr before returning. Re-entry, if it ever happens, falls back to the
 * arena exactly as before. */
static uint8_t vm_fmt_scratch[65536];
static int vm_fmt_scratch_busy;

static PyObject *vm_str_format_body(PyStr *fmt, PyObject *arg, uint8_t *scratch) {
    PyObject *single[1];
    PyObject **vals;
    uint16_t nvals;

    if (arg && arg->kind == PY_TUPLE) {
        vals = ((PyTuple *)arg)->items;
        nvals = ((PyTuple *)arg)->len;
    } else {
        single[0] = arg;
        vals = single;
        nvals = 1;
    }

    ReprBuf out;
    out.cap = 65535;
    out.len = 0;
    out.buf = scratch;
    if (!out.buf) return bm_error("MemoryError", 11);

    uint16_t vi = 0;
    for (uint32_t i = 0; i < fmt->len; i++) {
        uint8_t c = fmt->data[i];
        if (c != '%') { rb_put(&out, (const char *)&c, 1); continue; }
        i++;
        if (i >= fmt->len) return bm_error("ValueError", 10);

        int left = 0, zero = 0, plus = 0;
        uint32_t width = 0;
        int prec = -1;
        while (i < fmt->len) {
            uint8_t f = fmt->data[i];
            if (f == '-') left = 1;
            else if (f == '0') zero = 1;
            else if (f == '+') plus = 1;
            else if (f == ' ') { /* space flag: behave like no flag */ }
            else break;
            i++;
        }
        while (i < fmt->len && fmt->data[i] >= '0' && fmt->data[i] <= '9') {
            width = width * 10u + (uint32_t)(fmt->data[i] - '0');
            if (width > 512u) width = 512u;
            i++;
        }
        if (i < fmt->len && fmt->data[i] == '.') {
            i++;
            prec = 0;
            while (i < fmt->len && fmt->data[i] >= '0' && fmt->data[i] <= '9') {
                prec = prec * 10 + (fmt->data[i] - '0');
                if (prec > 512) prec = 512;
                i++;
            }
        }
        if (i >= fmt->len) return bm_error("ValueError", 10);
        uint8_t conv = fmt->data[i];
        if (conv == '%') { rb_put(&out, "%", 1); continue; }

        if (vi >= nvals) return bm_error("TypeError", 9);
        PyObject *v = vals[vi++];

        ReprBuf piece;
        piece.cap = 4096;
        piece.len = 0;
        piece.buf = (uint8_t *)py_arena_alloc(piece.cap, 8);
        if (!piece.buf) return bm_error("MemoryError", 11);

        if (conv == 's' || conv == 'r') {
            if (!v) return bm_error("TypeError", 9);
            rs_obj(sink_buf, &piece, v, 0, conv == 'r');
            if (prec >= 0 && piece.len > (uint32_t)prec) piece.len = (uint32_t)prec;
        } else if (conv == 'd' || conv == 'i' || conv == 'u' || conv == 'x' ||
                   conv == 'X' || conv == 'o') {
            if (!v || v->kind != PY_INT) return bm_error("TypeError", 9);
            int64_t iv = ((PyInt *)v)->value;
            char tmp[24];
            int tn = 0;
            if (conv == 'd' || conv == 'i' || conv == 'u') {
                tn = fmt_int(tmp, iv);
            } else {
                char digits[24];
                int dn = 0;
                uint64_t uv = (uint64_t)iv;
                const char *set = (conv == 'o') ? "01234567"
                                               : "0123456789abcdef";
                if (conv == 'X') set = "0123456789ABCDEF";
                if (uv == 0) digits[dn++] = '0';
                while (uv) { digits[dn++] = set[uv & 15u]; uv = (conv == 'o') ? (uv >> 3) : (uv >> 4); }
                while (dn > 0) tmp[tn++] = digits[--dn];
            }
            if (plus && iv >= 0) rb_put(&piece, "+", 1);
            rb_put(&piece, tmp, (uint32_t)tn);
        } else if (conv == 'c') {
            char ch;
            if (v && v->kind == PY_INT) ch = (char)((PyInt *)v)->value;
            else if (v && v->kind == PY_STR && ((PyStr *)v)->len == 1) ch = (char)((PyStr *)v)->data[0];
            else return bm_error("TypeError", 9);
            rb_put(&piece, &ch, 1);
        } else if (conv == 'f' || conv == 'F') {
            double dv;
            if (v && v->kind == PY_INT) dv = (double)((PyInt *)v)->value;
            else if (v && v->kind == PY_FLOAT) dv = ((PyFloat *)v)->value;
            else return bm_error("TypeError", 9);
            char tmp[64];
            int tn = fmt_float_prec(tmp, dv, prec < 0 ? 6 : prec);
            if (plus && tmp[0] != '-') rb_put(&piece, "+", 1);
            rb_put(&piece, tmp, (uint32_t)tn);
        } else {
            return bm_error("ValueError", 10);   /* unsupported conversion */
        }

        if (width > piece.len) {
            uint32_t pad = width - piece.len;
            if (left) {
                rb_put(&out, (const char *)piece.buf, piece.len);
                rb_fill(&out, ' ', pad);
            } else if (zero) {
                /* zero padding goes after the sign, like "%05d" -> "-0007" */
                uint32_t k = 0;
                if (piece.len && (piece.buf[0] == '-' || piece.buf[0] == '+' || piece.buf[0] == ' ')) {
                    rb_put(&out, (const char *)piece.buf, 1);
                    k = 1;
                }
                rb_fill(&out, '0', pad);
                rb_put(&out, (const char *)piece.buf + k, piece.len - k);
            } else {
                rb_fill(&out, ' ', pad);
                rb_put(&out, (const char *)piece.buf, piece.len);
            }
        } else {
            rb_put(&out, (const char *)piece.buf, piece.len);
        }
    }

    if (vi != nvals) return bm_error("TypeError", 9);   /* unused arguments */
    return py_str_new(out.buf, (uint16_t)out.len);
}

static PyObject *vm_str_format(PyStr *fmt, PyObject *arg) {
    if (!vm_fmt_scratch_busy) {
        vm_fmt_scratch_busy = 1;
        PyObject *r = vm_str_format_body(fmt, arg, vm_fmt_scratch);
        vm_fmt_scratch_busy = 0;
        return r;
    }
    /* Re-entered: give this call its own buffer. */
    uint8_t *tmp = (uint8_t *)py_arena_alloc(65535, 8);
    if (!tmp) return bm_error("MemoryError", 11);
    return vm_str_format_body(fmt, arg, tmp);
}

/* CPython's (start, end) slice bounds, clamped onto [0, len]. Negative values
 * count from the end, exactly like a slice. */
static void bm_bounds(int64_t len, int64_t *start, int64_t *end) {
    int64_t s = *start, e = *end;
    if (s < 0) { s += len; if (s < 0) s = 0; }
    if (s > len) s = len;
    if (e < 0) { e += len; if (e < 0) e = 0; }
    if (e > len) e = len;
    *start = s; *end = e;
}

static PyObject *bm_str_affix(const PyStr *s, PyObject *p, int at_end,
                              int64_t start, int64_t end) {
    if (!p || p->kind != PY_STR) return bm_error("TypeError", 9);
    PyStr *t = (PyStr *)p;
    bm_bounds((int64_t)s->len, &start, &end);
    if (end < start) end = start;              /* empty slice */
    uint32_t span = (uint32_t)(end - start);
    if (t->len > span) return py_false();
    uint32_t off = at_end ? (uint32_t)(end - t->len) : (uint32_t)start;
    return py_bool_new(memcmp(s->data + off, t->data, t->len) == 0);
}

static PyObject *bm_str_join(const PyStr *sep, PyObject *src) {
    PyObject *it = py_iter_new(src);
    if (!it) return bm_error("TypeError", 9);
    PyObject *parts = py_list_new();
    uint32_t total = 0;
    uint16_t cnt = 0;
    PyObject *v;
    while ((v = py_iter_next(it)) != 0) {
        if (v->kind != PY_STR) return bm_error("TypeError", 9);
        total += ((PyStr *)v)->len;
        cnt++;
        if (py_list_append((PyList *)parts, v) < 0) return bm_error("MemoryError", 11);
    }
    if (cnt > 1) total += (uint32_t)(cnt - 1) * sep->len;
    if (total > 65535) return bm_error("MemoryError", 11);
    uint8_t *buf = (uint8_t *)py_arena_alloc(total + 1, 8);
    if (!buf) return bm_error("MemoryError", 11);
    uint32_t w = 0;
    for (uint16_t i = 0; i < cnt; i++) {
        if (i) { memcpy(buf + w, sep->data, sep->len); w += sep->len; }
        PyStr *p = (PyStr *)((PyList *)parts)->items[i];
        memcpy(buf + w, p->data, p->len);
        w += p->len;
    }
    return py_str_new(buf, (uint16_t)w);
}

static PyObject *bm_str_find(const PyStr *s, PyObject *sub, int64_t start, int64_t end) {
    if (!sub || sub->kind != PY_STR) return bm_error("TypeError", 9);
    PyStr *t = (PyStr *)sub;
    /* A start past the end is "not found" even for an empty needle, which is
     * what CPython does: "abc".find("", 9) == -1, "abc".find("", 3) == 3. */
    if (start > (int64_t)s->len) return py_int_new(-1);
    bm_bounds((int64_t)s->len, &start, &end);
    if (end < start) return py_int_new(-1);
    if (t->len == 0) return py_int_new(start);
    for (int64_t i = start; i + (int64_t)t->len <= end; i++) {
        if (memcmp(s->data + i, t->data, t->len) == 0) return py_int_new(i);
    }
    return py_int_new(-1);
}

static PyObject *bm_str_count(const PyStr *s, PyObject *sub, int64_t start, int64_t end) {
    if (!sub || sub->kind != PY_STR) return bm_error("TypeError", 9);
    PyStr *t = (PyStr *)sub;
    bm_bounds((int64_t)s->len, &start, &end);
    if (end < start) return py_int_new(0);
    if (t->len == 0) return py_int_new(end - start + 1);
    int64_t c = 0;
    int64_t i = start;
    while (i + (int64_t)t->len <= end) {
        if (memcmp(s->data + i, t->data, t->len) == 0) { c++; i += t->len; }
        else i++;
    }
    return py_int_new(c);
}

/* mode 0 = isdigit, 1 = isalpha, 2 = isspace. Empty string is False, like
 * CPython. */
static PyObject *bm_str_test(const PyStr *s, int mode) {
    if (s->len == 0) return py_false();
    for (uint16_t i = 0; i < s->len; i++) {
        uint8_t c = s->data[i];
        int ok = (mode == 0) ? (c >= '0' && c <= '9')
               : (mode == 1) ? ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))
                             : bm_is_space(c);
        if (!ok) return py_false();
    }
    return py_true();
}

static PyObject *bm_str_call(uint16_t meth, PyStr *s, PyObject **args, uint16_t n) {
    switch (meth) {
    case PYBM_STR_SPLIT: {
        if (n > 2) return bm_error("TypeError", 9);
        PyObject *sep = (n >= 1) ? args[0] : 0;
        int64_t maxsplit = -1;
        if (n == 2 && !bm_int(args[1], &maxsplit)) return bm_error("TypeError", 9);
        return bm_str_split(s, sep, maxsplit);
    }
    case PYBM_STR_STRIP:
        if (n > 1) return bm_error("TypeError", 9);
        return bm_str_strip(s, n ? args[0] : 0, 1, 1);
    case PYBM_STR_LSTRIP:
        if (n > 1) return bm_error("TypeError", 9);
        return bm_str_strip(s, n ? args[0] : 0, 1, 0);
    case PYBM_STR_RSTRIP:
        if (n > 1) return bm_error("TypeError", 9);
        return bm_str_strip(s, n ? args[0] : 0, 0, 1);
    case PYBM_STR_UPPER:
        if (n) return bm_error("TypeError", 9);
        return bm_str_case(s, 1);
    case PYBM_STR_LOWER:
        if (n) return bm_error("TypeError", 9);
        return bm_str_case(s, 0);
    case PYBM_STR_TITLE:
        if (n) return bm_error("TypeError", 9);
        return bm_str_case(s, 2);
    case PYBM_STR_REPLACE: {
        if (n < 2 || n > 3) return bm_error("TypeError", 9);
        int64_t cnt = -1;
        if (n == 3 && !bm_int(args[2], &cnt)) return bm_error("TypeError", 9);
        return bm_str_replace(s, args[0], args[1], cnt);
    }
    case PYBM_STR_STARTSWITH:
    case PYBM_STR_ENDSWITH: {
        /* startswith(prefix[, start[, end]]) — the end argument used to be a
         * TypeError, so any code that bounded the search aborted the script. */
        if (n < 1 || n > 3) return bm_error("TypeError", 9);
        int64_t start = 0, end = (int64_t)s->len;
        if (n >= 2 && !bm_int(args[1], &start)) return bm_error("TypeError", 9);
        if (n >= 3 && !bm_int(args[2], &end)) return bm_error("TypeError", 9);
        /* A tuple (or list) of prefixes is legal in CPython and is how callers
         * test several possible extensions at once:
         *     'hello'.startswith(('x', 'he'))    -> True
         * It used to be a TypeError, which aborted the whole script. */
        if (args[0] && (args[0]->kind == PY_TUPLE || args[0]->kind == PY_LIST)) {
            uint16_t k = (args[0]->kind == PY_TUPLE) ? ((PyTuple *)args[0])->len
                                                     : ((PyList *)args[0])->len;
            PyObject **items = (args[0]->kind == PY_TUPLE) ? ((PyTuple *)args[0])->items
                                                           : ((PyList *)args[0])->items;
            for (uint16_t i = 0; i < k; i++) {
                PyObject *r = bm_str_affix(s, items[i], meth == PYBM_STR_ENDSWITH,
                                           start, end);
                if (!r) return 0;               /* non-str member: TypeError */
                if (py_is_truthy(r)) return r;
            }
            return py_bool_new(0);
        }
        return bm_str_affix(s, args[0], meth == PYBM_STR_ENDSWITH, start, end);
    }
    case PYBM_STR_JOIN:
        if (n != 1) return bm_error("TypeError", 9);
        return bm_str_join(s, args[0]);
    case PYBM_STR_FIND: {
        if (n < 1 || n > 3) return bm_error("TypeError", 9);
        int64_t start = 0, end = (int64_t)s->len;
        if (n >= 2 && !bm_int(args[1], &start)) return bm_error("TypeError", 9);
        if (n >= 3 && !bm_int(args[2], &end)) return bm_error("TypeError", 9);
        return bm_str_find(s, args[0], start, end);
    }
    case PYBM_STR_COUNT: {
        if (n < 1 || n > 3) return bm_error("TypeError", 9);
        int64_t start = 0, end = (int64_t)s->len;
        if (n >= 2 && !bm_int(args[1], &start)) return bm_error("TypeError", 9);
        if (n >= 3 && !bm_int(args[2], &end)) return bm_error("TypeError", 9);
        return bm_str_count(s, args[0], start, end);
    }
    case PYBM_STR_INDEX: {
        /* Same search as find(), but a miss is ValueError — `s.index(x)` used
         * to be an AttributeError, so scripts that catch ValueError never got
         * the chance. */
        if (n < 1 || n > 3) return bm_error("TypeError", 9);
        int64_t start = 0, end = (int64_t)s->len;
        if (n >= 2 && !bm_int(args[1], &start)) return bm_error("TypeError", 9);
        if (n >= 3 && !bm_int(args[2], &end)) return bm_error("TypeError", 9);
        PyObject *r = bm_str_find(s, args[0], start, end);
        if (r && r->kind == PY_INT && ((PyInt *)r)->value < 0)
            return bm_error("ValueError", 10);
        return r;
    }
    case PYBM_STR_ISDIGIT:
        if (n) return bm_error("TypeError", 9);
        return bm_str_test(s, 0);
    case PYBM_STR_ISALPHA:
        if (n) return bm_error("TypeError", 9);
        return bm_str_test(s, 1);
    case PYBM_STR_ISSPACE:
        if (n) return bm_error("TypeError", 9);
        return bm_str_test(s, 2);
    }
    return bm_error("TypeError", 9);
}

/* ------------------------------------------------------------------- set */

static PyObject *bm_set_call(uint16_t meth, PyDict *s, PyObject **args, uint16_t n) {
    switch (meth) {
    case PYBM_SET_ADD:
        if (n != 1) return bm_error("TypeError", 9);
        if (py_dict_set(s, args[0], 0) < 0) return bm_error("MemoryError", 11);
        return py_none();
    case PYBM_SET_DISCARD:
        if (n != 1) return bm_error("TypeError", 9);
        py_dict_del(s, args[0]);
        return py_none();
    case PYBM_SET_REMOVE:
        if (n != 1) return bm_error("TypeError", 9);
        if (py_dict_del(s, args[0]) < 0) return bm_error("KeyError", 8);
        return py_none();
    case PYBM_SET_CLEAR:
        if (n != 0) return bm_error("TypeError", 9);
        py_dict_clear(s);
        return py_none();
    case PYBM_SET_COPY: {
        if (n != 0) return bm_error("TypeError", 9);
        PyObject *out = py_set_new();
        uint16_t cnt = py_dict_len(s);
        for (uint16_t i = 0; i < cnt; i++) {
            PyObject *k = py_dict_key_at(s, i);
            if (k) py_dict_set((PyDict *)out, k, 0);
        }
        return out;
    }
    case PYBM_SET_UPDATE: {
        if (n != 1) return bm_error("TypeError", 9);
        PyObject *it = py_iter_new(args[0]);
        if (!it) return bm_error("TypeError", 9);
        PyObject *v;
        while ((v = py_iter_next(it)) != 0) {
            if (py_dict_set(s, v, 0) < 0) return bm_error("MemoryError", 11);
        }
        return py_none();
    }
    }
    return bm_error("TypeError", 9);
}

/* Dispatch on the method id. The kind is re-checked here rather than trusted:
 * the receiver is a plain PyObject* and a wrong id/kind pair would otherwise
 * reinterpret a dict as a list. */
static PyObject *bound_method_call(PyBoundMethod *bm, PyObject **args, uint16_t nargs,
                                   int sort_reverse) {
    if (!bm || !bm->self) return bm_error("TypeError", 9);
    PyObject *self = bm->self;
    uint16_t meth = bm->meth;

    /* Instance method: the raw function plus the receiver as `self`. */
    if (meth == PYBM_USER) {
        PyFunction *fn = (PyFunction *)bm->fn;
        if (!fn || fn->ob.kind != PY_FUNCTION) return bm_error("TypeError", 9);
        PyObject **argv = (PyObject **)py_arena_alloc(
            (uint32_t)((nargs + 1) * sizeof(PyObject *)), 8);
        if (!argv) return bm_error("MemoryError", 11);
        argv[0] = self;
        for (uint16_t i = 0; i < nargs; i++) argv[i + 1] = args[i];
        return call_user_function(fn, argv, (uint16_t)(nargs + 1), 0, 0, 0);
    }

    if (meth >= PYBM_LIST_APPEND && meth <= PYBM_LIST_SORT) {
        if (self->kind != PY_LIST) return bm_error("TypeError", 9);
        if (meth == PYBM_LIST_SORT) {
            if (nargs != 0) return bm_error("TypeError", 9);
            return bm_list_sort((PyList *)self, sort_reverse);
        }
        return bm_list_call(meth, (PyList *)self, args, nargs);
    }
    if (meth >= PYBM_DICT_GET && meth <= PYBM_DICT_COPY) {
        if (self->kind != PY_DICT) return bm_error("TypeError", 9);
        return bm_dict_call(meth, (PyDict *)self, args, nargs);
    }
    if (meth >= PYBM_STR_SPLIT && meth <= PYBM_STR_TITLE) {
        if (self->kind != PY_STR) return bm_error("TypeError", 9);
        return bm_str_call(meth, (PyStr *)self, args, nargs);
    }
    if (meth >= PYBM_SET_ADD && meth <= PYBM_SET_UPDATE) {
        if (self->kind != PY_SET) return bm_error("TypeError", 9);
        return bm_set_call(meth, (PyDict *)self, args, nargs);
    }
    return bm_error("TypeError", 9);
}

static PyObject *py_call(PyObject *func, PyObject **args, uint16_t nargs) {
    if (!func) return py_none();

    if (func->kind == PY_BOUND_METHOD) {
        return bound_method_call((PyBoundMethod *)func, args, nargs, 0);
    }

    if (func->kind == PY_BUILTIN_FN) {
        PyBuiltin *b = (PyBuiltin *)func;
        if (b->fn) return b->fn((PyObject *)args, nargs);
        return py_none();
    }

    if (func->kind == PY_CLASS) {
        /* Calling a class builds an object. Before this, `ValueError("x")`
         * fell through to the __call__ lookup, found nothing and returned
         * None — so `raise ValueError("x")` raised a *None*, which no
         * `except` clause could ever match. */
        PyClass *c = (PyClass *)func;
        if (class_is_exception(c)) {
            return py_exception_new(c, py_tuple_new(args, nargs));
        }
        return class_instantiate(c, args, nargs, 0, 0, 0);
    }

    if (func->kind == PY_FUNCTION) {
        return call_user_function((PyFunction *)func, args, nargs, 0, 0, 0);
    }

    /* Call an instance / class: __call__ attribute */
    PyStr *call_name = (PyStr *)py_str_new((const uint8_t *)"__call__", 8);
    PyObject *meth = py_get_attr(func, call_name);
    if (meth) return py_call(meth, args, nargs);

    return py_none();
}

/* Raise TypeError in the caller's frame: returns NULL like a failed call, and
 * leaves the exception in g_last_exception for OP_CALL_FUNCTION[_KW] to hand to
 * the frame that made the call. */
static PyObject *call_type_error(void) {
    PyObject *cls = py_dict_get((PyDict *)g_default_builtins,
                                (PyObject *)py_str_new((const uint8_t *)"TypeError", 9));
    g_last_exception = cls ? py_exception_new((PyClass *)cls, py_tuple_new(0, 0)) : 0;
    return 0;
}

static PyObject *py_call_kw(PyObject *func, PyObject **args, uint16_t nargs,
                            PyObject **names, PyObject **vals, uint16_t nkw) {
    if (!func) return py_none();

    if (func->kind == PY_BOUND_METHOD) {
        PyBoundMethod *bm = (PyBoundMethod *)func;
        if (bm->meth == PYBM_USER) {
            /* `p.method(x, k=1)`: prepend the receiver and let the ordinary
             * keyword binder check the names against the signature. */
            PyFunction *fn = (PyFunction *)bm->fn;
            if (!fn || fn->ob.kind != PY_FUNCTION) return bm_error("TypeError", 9);
            PyObject **argv = (PyObject **)py_arena_alloc(
                (uint32_t)((nargs + 1) * sizeof(PyObject *)), 8);
            if (!argv) return bm_error("MemoryError", 11);
            argv[0] = bm->self;
            for (uint16_t i = 0; i < nargs; i++) argv[i + 1] = args[i];
            return call_user_function(fn, argv, (uint16_t)(nargs + 1), names, vals, nkw);
        }
        if (nkw == 0) return bound_method_call(bm, args, nargs, 0);
        /* list.sort takes `key=` and `reverse=`, in either spelling order.
         * Only `reverse=` used to be recognised; `l.sort(key=len)` died with
         * TypeError while `sorted(l, key=len)` worked. */
        if (bm->meth == PYBM_LIST_SORT) {
            PyObject *keyfn = 0;
            int reverse = 0;
            for (uint16_t i = 0; i < nkw; i++) {
                if (!names[i] || names[i]->kind != PY_STR) return call_type_error();
                PyStr *nm = (PyStr *)names[i];
                if (nm->len == 3 && !memcmp(nm->data, "key", 3)) {
                    keyfn = vals[i];
                    if (keyfn && keyfn->kind == PY_NONE) keyfn = 0;
                } else if (nm->len == 7 && !memcmp(nm->data, "reverse", 7)) {
                    if (!vals[i]) return call_type_error();
                    reverse = py_is_truthy(vals[i]);
                } else {
                    return call_type_error();   /* unknown keyword */
                }
            }
            if (nargs != 0) return call_type_error();
            return bm_list_sort_key((PyList *)bm->self, keyfn, reverse);
        }
        return bm_error("TypeError", 9);
    }

    if (func->kind == PY_BUILTIN_FN) {
        PyBuiltin *b = (PyBuiltin *)func;
        if (b->fn == bi_print) return bi_print_kw(args, nargs, names, vals, nkw);
        if (b->fn == bi_sorted) return bi_sorted_impl(args, nargs, names, vals, nkw);
        if (b->fn == bi_max || b->fn == bi_min) {
            /* max/min(item, ..., key=f): `key` was the one keyword CPython
             * allows here and it used to be a hard TypeError. */
            PyObject *keyfn = 0;
            for (uint16_t i = 0; i < nkw; i++) {
                if (!names[i] || names[i]->kind != PY_STR) return call_type_error();
                PyStr *nm = (PyStr *)names[i];
                if (nm->len == 3 && !memcmp(nm->data, "key", 3)) {
                    keyfn = vals[i];
                    if (keyfn && keyfn->kind == PY_NONE) keyfn = 0;
                } else {
                    return call_type_error();
                }
            }
            return bi_extreme_key(args, nargs, b->fn == bi_max, keyfn);
        }
        if (b->fn == bi_enumerate && nkw == 1 && names[0] &&
            ((PyStr *)names[0])->ob.kind == PY_STR &&
            ((PyStr *)names[0])->len == 5 &&
            !memcmp(((PyStr *)names[0])->data, "start", 5)) {
            /* enumerate(x, start=n) — start is the one keyword CPython lets
             * this builtin take, and `enumerate("abc", start=1)` is the common
             * spelling. Everything else about it stays positional. */
            PyObject *argv[2];
            if (nargs != 1) return call_type_error();
            argv[0] = args[0];
            argv[1] = vals[0];
            return bi_enumerate((PyObject *)argv, 2);
        }
        if (b->fn == bi_dict) {
            /* dict(a=1, b=2): the keyword names ARE the keys. */
            PyObject *d = py_dict_new();
            for (uint16_t i = 0; i < nkw; i++) {
                if (names[i]) py_dict_set((PyDict *)d, names[i], vals[i]);
            }
            return d;
        }
        if (nkw == 0) return b->fn ? b->fn((PyObject *)args, nargs) : py_none();
        /* No other builtin has a keyword parameter list. Ignoring the values
         * would be the old "silently drop it" behaviour, so say no. */
        return call_type_error();
    }

    if (func->kind == PY_FUNCTION) {
        return call_user_function((PyFunction *)func, args, nargs, names, vals, nkw);
    }

    /* Classes: positional only (exception args tuple / instance creation). The
     * keyword values are dropped, but the call itself still happens — before
     * this the whole statement was lost at parse time. */
    if (func->kind == PY_CLASS) {
        PyClass *c = (PyClass *)func;
        if (class_is_exception(c)) return py_exception_new(c, py_tuple_new(args, nargs));
        /* Keywords used to be dropped here; `Point(x=1, y=2)` built an empty
         * instance. __init__ takes them like any other function. */
        return class_instantiate(c, args, nargs, names, vals, nkw);
    }

    PyStr *call_name = (PyStr *)py_str_new((const uint8_t *)"__call__", 8);
    PyObject *meth = py_get_attr(func, call_name);
    if (meth) return py_call_kw(meth, args, nargs, names, vals, nkw);

    return py_none();
}

/* -------------------------------------------------------------------------
 * `*expr` / `**expr` in a call
 * ------------------------------------------------------------------------- */

/* Append every element of `src` to `l`. Used by OP_LIST_EXTEND. Returns 0 when
 * src is not iterable, so the caller raises TypeError instead of quietly
 * calling with fewer arguments than the source asked for. */
static int list_extend_from(PyList *l, PyObject *src) {
    if (!l || !src) return 0;
    PyObject *it = py_iter_new(src);
    if (!it) return 0;
    PyObject *v;
    while ((v = py_iter_next(it)) != 0) {
        if (py_list_append(l, v) < 0) return 0;
    }
    return 1;
}

/* Merge `src` (a dict) into `d`. Duplicate keys are a TypeError, like CPython's
 * "got multiple values for keyword argument 'x'" — silently overwriting would
 * hide a call that names the same parameter twice. */
static int dict_merge_from(PyDict *d, PyObject *src) {
    if (!d || !src || src->kind != PY_DICT) return 0;
    PyDict *s = (PyDict *)src;
    uint16_t n = py_dict_len(s);
    for (uint16_t i = 0; i < n; i++) {
        PyObject *k = py_dict_key_at(s, i);
        if (!k) continue;
        if (k->kind != PY_STR) return 0;
        if (py_dict_has(d, k)) return 0;
        py_dict_set(d, k, py_dict_get(s, k));
    }
    return 1;
}

/* Merge a mapping into a dict *literal*. Unlike dict_merge_from() a repeated
 * key is not an error — CPython's literal rule is "the later one wins"
 * (`{**{'a': 1}, 'a': 2}` == {'a': 2}) — and the keys may be of any type,
 * because no parameter name is involved. */
static int dict_update_from(PyDict *d, PyObject *src) {
    if (!d || !src || src->kind != PY_DICT) return 0;
    PyDict *s = (PyDict *)src;
    uint16_t n = py_dict_len(s);
    for (uint16_t i = 0; i < n; i++) {
        PyObject *k = py_dict_key_at(s, i);
        if (!k) continue;
        py_dict_set(d, k, py_dict_get(s, k));
    }
    return 1;
}

/* Add every element of `src` to `set`. Used by OP_SET_EXTEND for `{*a, 1}`.
 * A set is the dict table with null values, so insertion goes through
 * py_dict_set; duplicates are simply overwritten, which is what a set wants. */
static int set_extend_from(PyObject *set, PyObject *src) {
    if (!set || set->kind != PY_SET || !src) return 0;
    PyObject *it = py_iter_new(src);
    if (!it) return 0;
    PyObject *v;
    while ((v = py_iter_next(it)) != 0) {
        if (py_dict_set((PyDict *)set, v, 0) < 0) return 0;
    }
    return 1;
}

/* -------------------------------------------------------------------------
 * Main interpreter loop — operates on a single PyFrame
 * ------------------------------------------------------------------------- */

/* Exception names are demanded at exactly the moment the arena may already be
 * exhausted — MemoryError itself. Raising it used to allocate three times
 * (name string, args tuple, exception object) into a full arena, so
 * vm_raise_builtin() returned with f->exc still NULL; the interpreter then ran
 * the next instruction, tripped the OOM flag again and looped forever inside a
 * `while` whose body allocates. That is why
 * nuspy-exec-selftest:arena_pressure_keeps_state (a 100000-iteration string
 * concat) never finished: the arena had room for a few more bytes in the old
 * build, not in this one. Keep the names as PyStr built once at install time,
 * and keep one preallocated MemoryError to hand out when nothing can be
 * allocated. */
typedef struct { const char *name; uint16_t len; PyStr *key; } ExcNameEntry;
static ExcNameEntry g_exc_names[] = {
    {"MemoryError",        11, 0},
    {"RuntimeError",       12, 0},
    {"TypeError",           9, 0},
    {"NameError",           9, 0},
    {"ValueError",         10, 0},
    {"IndexError",         10, 0},
    {"KeyError",            8, 0},
    {"AttributeError",     14, 0},
    {"ZeroDivisionError",  17, 0},
    {"OverflowError",      13, 0},
    {"StopIteration",      13, 0},
    {"ImportError",        11, 0},
};
static PyObject *g_oom_exc;   /* preallocated MemoryError instance */

static PyStr *exc_name_key(const char *name, uint16_t len) {
    for (unsigned i = 0; i < sizeof(g_exc_names) / sizeof(g_exc_names[0]); i++) {
        if (g_exc_names[i].key && g_exc_names[i].len == len &&
            memcmp(g_exc_names[i].name, name, len) == 0)
            return g_exc_names[i].key;
    }
    return (PyStr *)py_str_new((const uint8_t *)name, len);
}

/* Raise a builtin exception by name in the current frame. Used by the paths
 * that used to either push a NULL onto the operand stack (and take the next
 * operation down with a wild pointer) or silently return None. */
static void vm_raise_builtin(PyFrame *f, const char *name, uint16_t len) {
    PyStr *key = exc_name_key(name, len);
    PyObject *cls = key ? py_dict_get((PyDict *)f->builtins, (PyObject *)key) : 0;
    if (!cls) {
        key = exc_name_key("RuntimeError", 12);
        cls = key ? py_dict_get((PyDict *)f->builtins, (PyObject *)key) : 0;
    }
    /* Arena full: nothing below can allocate, so reuse the preallocated
     * instance rather than dropping the exception on the floor. */
    if (py_arena_oom() || !cls) {
        if (g_oom_exc) f->exc = g_oom_exc;
        return;
    }
    PyObject *args = py_tuple_new(0, 0);
    PyObject *ex = args ? py_exception_new((PyClass *)cls, args) : 0;
    if (ex) f->exc = ex;
    else if (g_oom_exc) f->exc = g_oom_exc;
}

/* -------------------------------------------------------------------------
 * "Missing is not None"
 *
 * Reading an attribute that does not exist, or a name that was never bound,
 * used to push a NULL (arena zero) slot and the rest of the program then saw
 * it as None: `obj.missing("x")` printed nothing and exited 0, `undefined_name`
 * evaluated to None. None of that is Python — the failure vanished silently.
 * The helpers below give these paths the exception CPython raises, with the
 * message CPython prints.
 * ------------------------------------------------------------------------- */

/* Type name of `o` as CPython writes it in AttributeError. Instances and
 * exceptions report their class name ('C' rather than 'object'), which is what
 * a reader needs to know when the message says an attribute is missing. */
static void py_type_name(PyObject *o, const char **out, uint32_t *len) {
    if (!o) { *out = "NoneType"; *len = 8; return; }
    if (o->kind == PY_INSTANCE) {
        PyInstance *in = (PyInstance *)o;
        if (in->cls && in->cls->name && in->cls->name->len) {
            *out = (const char *)in->cls->name->data;
            *len = in->cls->name->len;
            return;
        }
    }
    if (o->kind == PY_EXCEPTION) {
        PyException *ex = (PyException *)o;
        if (ex->cls && ex->cls->name && ex->cls->name->len) {
            *out = (const char *)ex->cls->name->data;
            *len = ex->cls->name->len;
            return;
        }
    }
    switch (o->kind) {
    case PY_NONE:          *out = "NoneType"; *len = 8; return;
    case PY_BOOL:          *out = "bool"; *len = 4; return;
    case PY_INT:           *out = "int"; *len = 3; return;
    case PY_FLOAT:         *out = "float"; *len = 5; return;
    case PY_STR:           *out = "str"; *len = 3; return;
    case PY_LIST:          *out = "list"; *len = 4; return;
    case PY_TUPLE:         *out = "tuple"; *len = 5; return;
    case PY_DICT:          *out = "dict"; *len = 4; return;
    case PY_SET:           *out = "set"; *len = 3; return;
    case PY_FUNCTION:      *out = "function"; *len = 8; return;
    case PY_CLASS:         *out = "type"; *len = 4; return;
    case PY_INSTANCE:      *out = "object"; *len = 6; return;
    case PY_MODULE:        *out = "module"; *len = 6; return;
    case PY_EXCEPTION:     *out = "Exception"; *len = 9; return;
    case PY_CODE:          *out = "code"; *len = 4; return;
    case PY_BUILTIN_FN:    *out = "builtin_function_or_method"; *len = 26; return;
    case PY_ITER:          *out = "iterator"; *len = 8; return;
    case PY_BOUND_METHOD:  *out = "builtin_function_or_method"; *len = 26; return;
    default:               *out = "object"; *len = 6; return;
    }
}

/* Raise `clsname` inside f with a single string argument, so `except X as e:
 * print(e)` shows the same sentence CPython would. Long names are clipped: the
 * message is cosmetic, the exception class is what the program reacts to. */
static void vm_raise_msg(PyFrame *f, const char *clsname, uint16_t clslen, PyStr *msg) {
    PyObject *cls = py_dict_get((PyDict *)f->builtins,
                                (PyObject *)py_str_new((const uint8_t *)clsname, clslen));
    if (!cls) cls = py_dict_get((PyDict *)f->builtins,
                                (PyObject *)py_str_new((const uint8_t *)"RuntimeError", 12));
    if (!cls) return;
    PyObject *args[1];
    args[0] = (PyObject *)msg;
    f->exc = py_exception_new((PyClass *)cls, py_tuple_new(args, msg ? 1 : 0));
}

static uint32_t msg_append(char *buf, uint32_t n, uint32_t cap, const char *s, uint32_t max) {
    uint32_t k = 0;
    while (s[k] && k < max && n < cap) buf[n++] = s[k++];
    return n;
}

static uint32_t msg_append_bytes(char *buf, uint32_t n, uint32_t cap,
                                 const uint8_t *s, uint32_t lenes, uint32_t max) {
    for (uint32_t k = 0; k < lenes && k < max && n < cap; k++) buf[n++] = (char)s[k];
    return n;
}

/* Decimal digits for a small unsigned value, appended into a message buffer. */
static uint32_t msg_append_uint(char *buf, uint32_t n, uint32_t cap, uint32_t v) {
    char tmp[12];
    uint32_t k = 0;
    if (v == 0) tmp[k++] = '0';
    while (v > 0 && k < sizeof(tmp)) { tmp[k++] = (char)('0' + (v % 10)); v /= 10; }
    while (k > 0 && n < cap) buf[n++] = tmp[--k];
    return n;
}

static void vm_raise_attr_error(PyFrame *f, PyObject *o, PyStr *name) {
    char buf[192];
    uint32_t n = 0;
    const char *tn;
    uint32_t tnl;
    py_type_name(o, &tn, &tnl);
    n = msg_append(buf, n, sizeof(buf), "'", 1);
    n = msg_append_bytes(buf, n, sizeof(buf), (const uint8_t *)tn, tnl, 40);
    n = msg_append(buf, n, sizeof(buf), "' object has no attribute '", 28);
    if (name) n = msg_append_bytes(buf, n, sizeof(buf), name->data, name->len, 64);
    n = msg_append(buf, n, sizeof(buf), "'", 1);
    vm_raise_msg(f, "AttributeError", 14, (PyStr *)py_str_new((const uint8_t *)buf, n));
}

static void vm_raise_name_error(PyFrame *f, PyStr *name) {
    char buf[112];
    uint32_t n = 0;
    n = msg_append(buf, n, sizeof(buf), "name '", 6);
    if (name) n = msg_append_bytes(buf, n, sizeof(buf), name->data, name->len, 64);
    n = msg_append(buf, n, sizeof(buf), "' is not defined", 16);
    vm_raise_msg(f, "NameError", 9, (PyStr *)py_str_new((const uint8_t *)buf, n));
}

/* Is this operand a numeric zero? Decides whether a failed `/`, `//` or `%`
 * is a ZeroDivisionError or a plain TypeError (str / list operands). */
static int vm_is_numeric_zero(PyObject *o) {
    if (!o) return 0;
    if (o->kind == PY_INT)   return ((PyInt *)o)->value == 0;
    if (o->kind == PY_BOOL)  return o != py_true();
    if (o->kind == PY_FLOAT) return ((PyFloat *)o)->value == 0.0;
    return 0;
}

/* `/`, `//` and `%` used to push whatever the numeric helper returned — NULL
 * for a zero divisor — and every later opcode read that as None. `print(1 / 0)`
 * printed "None" and `except ZeroDivisionError:` never fired. The helpers
 * already say "no result", so turn it into the exception CPython raises. */
static void vm_push_arith(PyFrame *f, PyObject *a, PyObject *b, PyObject *r) {
    (void)a;
    if (r) { vm_push(f, r); return; }
    if (vm_is_numeric_zero(b)) vm_raise_builtin(f, "ZeroDivisionError", 17);
    else vm_raise_builtin(f, "TypeError", 9);
}

/* `**`, `<<` and `>>` report why they failed instead of only returning NULL, so
 * `0 ** -1`, `2 ** 100` and `1 << -1` raise what CPython raises instead of
 * yielding NULL (printed as None) or a masked/overflowed number. */
static void vm_push_num_err(PyFrame *f, int err) {
    switch (err) {
    case PY_NUM_ZDIV:     vm_raise_builtin(f, "ZeroDivisionError", 17); break;
    case PY_NUM_OVERFLOW: vm_raise_builtin(f, "OverflowError", 13); break;
    case PY_NUM_VALUE:    vm_raise_builtin(f, "ValueError", 10); break;
    /* negative base with a fractional exponent is a complex number there,
     * and this VM has no complex type */
    case PY_NUM_COMPLEX:
    default:              vm_raise_builtin(f, "TypeError", 9); break;
    }
}

static int32_t py_vm_run_frame(PyFrame *f) {
    while (1) {
        /* An allocation that could not be served leaves its NULL somewhere on
         * the operand stack (py_add of two strings, BUILD_LIST, ...). Report it
         * here, at the instruction boundary, so the program stops with
         * MemoryError instead of computing on NULLs. Checked before the opcode
         * is fetched so no instruction is skipped. */
        if (py_arena_oom()) {
            py_arena_clear_oom();
            vm_raise_builtin(f, "MemoryError", 11);
            if (f->exc) {
                if (vm_unwind(f) < 0) return -1;
                continue;
            }
        }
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
            /* class body namespace → globals → builtins */
            PyStr *name = (PyStr *)code_get_names(f->code)[arg];
            PyObject *v = 0;
            if (f->ns) v = py_dict_get((PyDict *)f->ns, (PyObject *)name);
            if (!v) v = py_dict_get((PyDict *)f->globals, (PyObject *)name);
            if (!v) v = py_dict_get((PyDict *)f->builtins, (PyObject *)name);
            if (!v) { vm_raise_name_error(f, name); break; }
            vm_push(f, v);
            break;
        }
        case OP_STORE_NAME: {
            PyStr *name = (PyStr *)code_get_names(f->code)[arg];
            PyObject *v = vm_pop(f);
            /* Inside a class body the binding belongs to the class namespace,
             * not to the module: storing into globals leaked every class
             * attribute into the enclosing scope. */
            PyDict *d = f->ns ? (PyDict *)f->ns : (PyDict *)f->globals;
            py_dict_set(d, (PyObject *)name, v);
            break;
        }
        case OP_DELETE_NAME: {
            PyStr *name = (PyStr *)code_get_names(f->code)[arg];
            PyDict *d = f->ns ? (PyDict *)f->ns : (PyDict *)f->globals;
            if (py_dict_del(d, (PyObject *)name) < 0)
                vm_raise_name_error(f, name);
            break;
        }

        /* Reading an unassigned local used to push NULL (arena zero) and the next
 * opcode dereferenced it. CPython raises UnboundLocalError; a bare NameError
 * carries the same meaning here. */
        case OP_LOAD_FAST:
            if (!f->locals[arg]) { vm_raise_builtin(f, "NameError", 9); break; }
            vm_push(f, f->locals[arg]);
            break;
        case OP_STORE_FAST:   f->locals[arg] = vm_pop(f); break;
        case OP_DELETE_FAST:  f->locals[arg] = 0; break;

        /* Closure access. The operand is a name index (see the compiler's
         * rewrite_cells): the cell is looked up by name so a local that turns
         * out to be captured after its first use still resolves. */
        case OP_LOAD_DEREF: {
            PyStr *name = (PyStr *)code_get_names(f->code)[arg];
            PyObject *cell = vm_cell_by_name(f, name);
            if (!cell) { vm_raise_name_error(f, name); break; }
            PyObject *v = cell_get(cell);
            if (!v) { vm_raise_name_error(f, name); break; }
            vm_push(f, v);
            break;
        }
        case OP_STORE_DEREF: {
            PyStr *name = (PyStr *)code_get_names(f->code)[arg];
            PyObject *cell = vm_cell_by_name(f, name);
            PyObject *v = vm_pop(f);
            if (!cell) { vm_raise_name_error(f, name); break; }
            cell_set(cell, v);
            break;
        }
        case OP_DELETE_DEREF: {
            PyStr *name = (PyStr *)code_get_names(f->code)[arg];
            PyObject *cell = vm_cell_by_name(f, name);
            if (!cell || !cell_get(cell)) { vm_raise_name_error(f, name); break; }
            cell_clear(cell);
            break;
        }
        case OP_UNPACK_SEQUENCE: {
            /* Target side of `a, b = ...` / `for k, v in ...`: pull `arg`
             * elements out of the sequence on top of the stack and push them
             * back in reverse, so the stores that follow (emitted left to
             * right) pop the left-hand element first. */
            PyObject *seq = vm_pop(f);
            PyObject **items = 0;
            uint16_t len = 0;
            if (seq && seq->kind == PY_TUPLE) {
                items = ((PyTuple *)seq)->items;
                len = ((PyTuple *)seq)->len;
            } else if (seq && seq->kind == PY_LIST) {
                items = ((PyList *)seq)->items;
                len = ((PyList *)seq)->len;
            } else {
                /* CPython: "cannot unpack non-iterable int object". */
                char tbuf[96];
                uint32_t tn_len = 0;
                const char *tn = "NoneType";
                uint32_t tlen = 8;
                if (seq) py_type_name(seq, &tn, &tlen);
                tn_len = msg_append(tbuf, tn_len, sizeof(tbuf), "cannot unpack non-iterable ", 27);
                tn_len = msg_append_bytes(tbuf, tn_len, sizeof(tbuf), (const uint8_t *)tn, tlen, 40);
                tn_len = msg_append(tbuf, tn_len, sizeof(tbuf), " object", 7);
                vm_raise_msg(f, "TypeError", 9,
                             (PyStr *)py_str_new((const uint8_t *)tbuf, (uint16_t)tn_len));
                break;
            }
            if (len != arg) {
                /* CPython wording: "not enough values to unpack (expected 3,
                 * got 2)" — the shape matters when a program prints the
                 * message. */
                char buf[64];
                uint16_t n = 0;
                const char *head = len < arg ? "not enough values to unpack" : "too many values to unpack";
                n = str_len(head);
                for (uint16_t i = 0; i < n; i++) buf[i] = head[i];
                n = (uint16_t)msg_append(buf, n, sizeof(buf), " (expected ", 11);
                n = msg_append_uint(buf, n, sizeof(buf), arg);
                n = (uint16_t)msg_append(buf, n, sizeof(buf), ", got ", 6);
                n = msg_append_uint(buf, n, sizeof(buf), len);
                n = (uint16_t)msg_append(buf, n, sizeof(buf), ")", 1);
                vm_raise_msg(f, "ValueError", 10,
                             (PyStr *)py_str_new((const uint8_t *)buf, n));
                break;
            }
            for (int i = (int)arg - 1; i >= 0; i--) vm_push(f, items[i]);
            break;
        }

        /* --- comprehensions ------------------------------------------- */
        /* One slot per open clause sits between the accumulator and the value
         * being added, so `arg` (the clause count) is exactly the distance from
         * the top of the stack down to the container. That is what lets a
         * nested comprehension — `[[y for y in r] for r in m]` — reuse the same
         * opcode: its own accumulator is reached with its own (smaller) count. */
        case OP_LIST_COMP_APPEND:
        case OP_SET_COMP_ADD: {
            PyObject *v = vm_pop(f);
            if (f->sp <= arg) { vm_raise_builtin(f, "RuntimeError", 12); break; }
            PyObject *acc = f->stack[f->sp - 1 - arg];
            int ok;
            if (op == OP_LIST_COMP_APPEND) {
                if (!acc || acc->kind != PY_LIST) { vm_raise_builtin(f, "TypeError", 9); break; }
                ok = py_list_append((PyList *)acc, v ? v : py_none()) >= 0;
            } else {
                if (!acc || acc->kind != PY_SET) { vm_raise_builtin(f, "TypeError", 9); break; }
                ok = py_dict_set((PyDict *)acc, v ? v : py_none(), 0) >= 0;
            }
            if (!ok) vm_raise_builtin(f, "MemoryError", 11);
            break;
        }
        case OP_DICT_COMP_SET: {
            PyObject *val = vm_pop(f);
            PyObject *key = vm_pop(f);
            /* Both the key and the value are popped, so the stack is back to
             * [acc, cursor x arg] and the dict sits arg+1 slots down — the same
             * arithmetic the list/set forms use. */
            if (f->sp < arg + 1) { vm_raise_builtin(f, "RuntimeError", 12); break; }
            PyObject *acc = f->stack[f->sp - 1 - arg];
            if (!acc || acc->kind != PY_DICT) { vm_raise_builtin(f, "TypeError", 9); break; }
            if (py_dict_set((PyDict *)acc, key ? key : py_none(), val ? val : py_none()) < 0)
                vm_raise_builtin(f, "MemoryError", 11);
            break;
        }

        case OP_LOAD_GLOBAL: {
            PyStr *name = (PyStr *)code_get_names(f->code)[arg];
            PyObject *v = py_dict_get((PyDict *)f->builtins, (PyObject *)name);
            if (!v) v = py_dict_get((PyDict *)f->globals, (PyObject *)name);
            if (!v) { vm_raise_name_error(f, name); break; }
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
            PyObject *v = py_get_attr(o, name);
            /* A missing attribute used to push NULL, which every later op read
             * as None: `obj.nope()` then "worked" and did nothing. */
            if (!v) { vm_raise_attr_error(f, o, name); break; }
            vm_push(f, v);
            break;
        }
        case OP_STORE_ATTR: {
            PyObject *v = vm_pop(f);
            PyObject *o = vm_pop(f);
            PyStr *name = (PyStr *)code_get_names(f->code)[arg];
            /* ints/strs/lists have no writable attributes; storing into one was
             * a silent no-op, so the assignment looked like it happened. */
            if (py_set_attr(o, name, v) < 0) vm_raise_attr_error(f, o, name);
            break;
        }
        case OP_DELETE_ATTR: {
            PyObject *o = vm_pop(f);
            PyStr *name = (PyStr *)code_get_names(f->code)[arg];
            /* `del obj.name` used to store a NULL value: the key stayed in the
             * dict and a later read looked like "never set". Delete the entry
             * for real, and say so when there was nothing to delete. */
            if (py_del_attr(o, name) < 0) vm_raise_attr_error(f, o, name);
            break;
        }

        case OP_LOAD_SUBSCR: {
            PyObject *k = vm_pop(f);
            PyObject *o = vm_pop(f);
            vm_push(f, py_get_subscr(o, k));
            break;
        }
        case OP_LOAD_SLICE: {
            /* `x[a:b:c]`: the object, then the parts that were spelled, in
             * the order lower / upper / step. `arg` bit 0/1/2 says which of
             * them are on the stack; a missing part keeps Python's default
             * for the step's direction (see vm_slice_bounds). */
            PyObject *parts[3];
            PyObject *o, *r;
            int i, have = 0;
            /* The parts must land contiguously from index 0 in the order lower,
             * upper, step — vm_slice_apply() walks them in that order. Popping
             * straight into parts[2]/[1]/[0] left parts[0] uninitialised
             * whenever `lower` was omitted (`s[:-1]` then sliced on whatever
             * happened to be on the stack). */
            if (arg & 1u) have++;
            if (arg & 2u) have++;
            if (arg & 4u) have++;
            i = have - 1;
            if (arg & 4u) parts[i--] = vm_pop(f);
            if (arg & 2u) parts[i--] = vm_pop(f);
            if (arg & 1u) parts[i--] = vm_pop(f);
            o = vm_pop(f);
            r = vm_slice_apply(o, arg, parts);
            if (r) { vm_push(f, r); break; }
            if (g_last_exception) f->exc = g_last_exception;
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
            /* `del obj[k]` used to be compiled as "store NULL into obj[k]", so
             * the key stayed put and merely printed as None. py_del_subscr()
             * really removes the entry and reports what CPython would raise. */
            PyObject *k = vm_pop(f);
            PyObject *o = vm_pop(f);
            int rc = py_del_subscr(o, k);
            if (rc == -2)      vm_raise_builtin(f, "TypeError", 9);
            else if (rc < 0) {
                if (o && o->kind == PY_LIST) vm_raise_builtin(f, "IndexError", 10);
                else                         vm_raise_builtin(f, "KeyError", 8);
            }
            break;
        }

        /* Binary ops */
        case OP_BINARY_ADD:      { PyObject *b=vm_pop(f), *a=vm_pop(f); vm_push(f, py_add(a,b)); break; }
        case OP_BINARY_SUB:      { PyObject *b=vm_pop(f), *a=vm_pop(f); vm_push(f, py_sub(a,b)); break; }
        case OP_BINARY_MUL:      { PyObject *b=vm_pop(f), *a=vm_pop(f); vm_push(f, py_mul(a,b)); break; }
        case OP_BINARY_DIV:      { PyObject *b=vm_pop(f), *a=vm_pop(f); vm_push_arith(f, a, b, py_div(a,b)); break; }
        case OP_BINARY_MOD:      { PyObject *b=vm_pop(f), *a=vm_pop(f);
                                   /* An str on the left of `%` is printf-style
                                    * formatting, not a remainder; only the
                                    * numeric case goes to py_mod(). */
                                   if (a && a->kind == PY_STR) {
                                       PyObject *r = vm_str_format((PyStr *)a, b);
                                       if (r) vm_push(f, r);
                                       else if (g_last_exception) f->exc = g_last_exception;
                                       break;
                                   }
                                   vm_push_arith(f, a, b, py_mod(a,b)); break; }
        case OP_BINARY_FLOORDIV: { PyObject *b=vm_pop(f), *a=vm_pop(f); vm_push_arith(f, a, b, py_floordiv(a,b)); break; }
        case OP_BINARY_POWER:    { PyObject *b=vm_pop(f), *a=vm_pop(f);
                                    int err = PY_NUM_OK;
                                    PyObject *r = py_pow_err(a, b, &err);
                                    if (r) vm_push(f, r); else vm_push_num_err(f, err);
                                    break; }
        case OP_BINARY_AND:      { PyObject *b=vm_pop(f), *a=vm_pop(f); vm_push(f, py_bool_new(py_is_truthy(a) && py_is_truthy(b))); break; }
        case OP_BINARY_OR:       { PyObject *b=vm_pop(f), *a=vm_pop(f); vm_push(f, py_bool_new(py_is_truthy(a) || py_is_truthy(b))); break; }
        case OP_BINARY_XOR:      { PyObject *b=vm_pop(f), *a=vm_pop(f); vm_push(f, py_bool_new((py_is_truthy(a) != py_is_truthy(b)))); break; }
        case OP_BINARY_LSHIFT:   { PyObject *b=vm_pop(f), *a=vm_pop(f);
                                    int err = PY_NUM_OK;
                                    PyObject *r = py_shift(a, b, 1, &err);
                                    if (r) vm_push(f, r); else vm_push_num_err(f, err);
                                    break; }
        case OP_BINARY_RSHIFT:   { PyObject *b=vm_pop(f), *a=vm_pop(f);
                                    int err = PY_NUM_OK;
                                    PyObject *r = py_shift(a, b, 0, &err);
                                    if (r) vm_push(f, r); else vm_push_num_err(f, err);
                                    break; }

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
        case OP_POP_JUMP_IF_NONE: {
            PyObject *v = vm_pop(f);
            if (!v || v->kind == PY_NONE) f->ip = code_get_bc(f->code) + arg;
            break;
        }
        case OP_POP_JUMP_IF_NOT_NONE: {
            PyObject *v = vm_pop(f);
            if (v && v->kind != PY_NONE) f->ip = code_get_bc(f->code) + arg;
            break;
        }
        /* Peek-and-maybe-pop, the CPython form a comparison chain needs: when
         * the value is false it stays on the stack (it *is* the chain's
         * answer) and we jump; when it is true it is dropped and the next
         * comparison runs. The compiler emitted this opcode from the start but
         * the VM had no case for it, so any chain would have hit "unknown
         * opcode". */
        case OP_JUMP_IF_FALSE_OR_POP: {
            PyObject *v = (f->sp > 0) ? f->stack[f->sp - 1] : 0;
            if (!py_is_truthy(v)) f->ip = code_get_bc(f->code) + arg;
            else (void)vm_pop(f);
            break;
        }
        case OP_JUMP_IF_TRUE_OR_POP: {
            PyObject *v = (f->sp > 0) ? f->stack[f->sp - 1] : 0;
            if (py_is_truthy(v)) f->ip = code_get_bc(f->code) + arg;
            else (void)vm_pop(f);
            break;
        }
        case OP_LOAD_NEXT: {
            /* `for` loops (CPython FOR_ITER): the sequence lives in one operand
             * stack slot. On the first visit we wrap it in a PyIter in place;
             * each visit yields the next element, and when the sequence is
             * exhausted we jump to `arg` without pushing anything. `arg` is the
             * loop's exit label, which pops the cursor. */
            if (f->sp == 0) { f->ip = code_get_bc(f->code) + arg; break; }
            PyObject *top = f->stack[f->sp - 1];
            if (!top || top->kind != PY_ITER) {
                PyObject *it = py_iter_new(top);
                if (!it) { f->ip = code_get_bc(f->code) + arg; break; }
                f->stack[f->sp - 1] = it;
                top = it;
            }
            PyObject *val = py_iter_next(top);
            if (!val) { f->ip = code_get_bc(f->code) + arg; break; }
            vm_push(f, val);
            break;
        }

        /* --- exception handling -------------------------------------- */
        case OP_SETUP_FINALLY:
        case OP_SETUP_EXCEPT: {
            /* Remember where to resume and how deep the operand stack was, so
             * a raise inside the protected region can cut back to that level
             * before entering the handler. Arg = handler bytecode offset.
             * The kind decides what a `return` does with this block: except
             * blocks are dropped, finally bodies are run first. */
            if (f->nblocks >= PY_BLOCK_DEPTH) {
                f->exc = py_exception_new(
                    (PyClass *)py_dict_get(
                        (PyDict *)f->builtins,
                        (PyObject *)py_str_new((const uint8_t *)"RuntimeError", 12)),
                    py_tuple_new(0, 0));
                break;
            }
            PyBlock *b = &f->blocks[f->nblocks++];
            b->sp = f->sp;
            b->target = arg;
            b->kind = (op == OP_SETUP_FINALLY) ? PY_BLOCK_FINALLY : PY_BLOCK_EXCEPT;
            break;
        }
        case OP_POP_FINALLY: {
            /* Normal completion of the protected region: drop the block so the
             * handlers below are not reachable by a later exception. */
            if (f->nblocks > 0) f->nblocks--;
            break;
        }
        case OP_JUMP_UNWIND: {
            /* `break` / `continue` that leaves a `try:` on the way out. The old
             * encoding was POP_FINALLY + JUMP_ABSOLUTE, which threw the block
             * away and skipped the finally body entirely. Park the landing
             * offset and walk the blocks like a return does; the finally body's
             * trailing RERAISE resumes the jump (see OP_RERAISE). */
            f->jump_target = arg;
            f->jump_set = 1;
            if (!vm_run_finally(f)) break;
            f->jump_set = 0;
            f->ip = code_get_bc(f->code) + arg;
            break;
        }
        case OP_EXCEPT_MATCH: {
            /* Stack: [exc, cls] -> [exc, bool]. The exception stays put so the
             * next clause can be tested against it. */
            PyObject *cls = vm_pop(f);
            PyObject *exc = (f->sp > 0) ? f->stack[f->sp - 1] : 0;
            int hit = py_exception_matches(exc, cls);
            vm_push(f, hit ? py_true() : py_false());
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
            /* py_call returns NULL when the callee frame died on an exception;
             * hand it to this frame so a surrounding `try:` can catch what the
             * function raised instead of silently pushing None. */
            if (!result && g_last_exception) f->exc = g_last_exception;
            vm_push(f, result ? result : py_none());
            break;
        }

        case OP_CALL_FUNCTION_KW: {
            uint16_t npos = (uint16_t)(arg & 0xFF);
            uint16_t nkw  = (uint16_t)((arg >> 8) & 0xFF);
            uint16_t total = (uint16_t)(npos + nkw);
            PyObject **vals = (PyObject **)py_arena_alloc(
                (uint32_t)(total * sizeof(PyObject *)), 8);
            PyObject **names = nkw ? (PyObject **)py_arena_alloc(
                (uint32_t)(nkw * sizeof(PyObject *)), 8) : 0;
            if (!vals || (nkw && !names)) { vm_raise_builtin(f, "MemoryError", 11); break; }
            /* pushed order: func, pos..., kw values..., kw names... */
            for (uint16_t i = nkw; i > 0; i--) names[i - 1] = vm_pop(f);
            for (uint16_t i = total; i > 0; i--) vals[i - 1] = vm_pop(f);
            PyObject *func = vm_pop(f);
            PyObject *result = py_call_kw(func, vals, npos, names, vals + npos, nkw);
            if (!result && g_last_exception) f->exc = g_last_exception;
            vm_push(f, result ? result : py_none());
            break;
        }

        case OP_LIST_EXTEND: {
            /* `*expr` in a call: append what the iterable yields to the
             * argument list being built. Before this the star stayed in the
             * token stream, parse_expr() turned it into a value and
             * `print(*[1, 2])` printed "None 2". */
            PyObject *src = vm_pop(f);
            PyObject *lst = vm_pop(f);
            if (!lst || lst->kind != PY_LIST || !list_extend_from((PyList *)lst, src)) {
                vm_push(f, py_none());
                vm_raise_builtin(f, "TypeError", 9);
                break;
            }
            vm_push(f, lst);
            break;
        }

        case OP_DICT_MERGE: {
            /* `**expr` in a call: merge the mapping into the keyword dict. */
            PyObject *src = vm_pop(f);
            PyObject *d = vm_pop(f);
            if (!d || d->kind != PY_DICT || !dict_merge_from((PyDict *)d, src)) {
                vm_push(f, py_none());
                vm_raise_builtin(f, "TypeError", 9);
                break;
            }
            vm_push(f, d);
            break;
        }

        case OP_CALL_FUNCTION_EX: {
            /* Stack: func, args list, kwargs dict (or None). The counts are only
             * known now, so the list and dict are unpacked here and handed to
             * the same dispatchers the counted call opcodes use. */
            PyObject *kwd = vm_pop(f);
            PyObject *argl = vm_pop(f);
            PyObject *func = vm_pop(f);
            if (!argl || argl->kind != PY_LIST) { vm_raise_builtin(f, "TypeError", 9); break; }
            PyList *l = (PyList *)argl;
            uint16_t npos = l->len;
            int use_kw = kwd && kwd->kind == PY_DICT && py_dict_len((PyDict *)kwd) > 0;
            uint16_t nkw = use_kw ? py_dict_len((PyDict *)kwd) : 0;
            uint16_t total = (uint16_t)(npos + nkw);
            PyObject **vals = (PyObject **)py_arena_alloc(
                (uint32_t)((total + 1) * sizeof(PyObject *)), 8);
            PyObject **names = nkw ? (PyObject **)py_arena_alloc(
                (uint32_t)(nkw * sizeof(PyObject *)), 8) : 0;
            if (!vals || (nkw && !names)) { vm_raise_builtin(f, "MemoryError", 11); break; }
            for (uint16_t i = 0; i < npos; i++) vals[i] = l->items ? l->items[i] : 0;
            for (uint16_t k = 0; k < nkw; k++) {
                names[k] = py_dict_key_at((PyDict *)kwd, k);
                vals[npos + k] = names[k] ? py_dict_get((PyDict *)kwd, names[k]) : 0;
            }
            PyObject *result = use_kw
                ? py_call_kw(func, vals, npos, names, vals + npos, nkw)
                : py_call(func, vals, npos);
            if (!result && g_last_exception) f->exc = g_last_exception;
            vm_push(f, result ? result : py_none());
            break;
        }

        case OP_DICT_UPDATE: {
            /* `{**a, 'b': 1}` — the literal rule: a later key overrides an
             * earlier one instead of raising. */
            PyObject *src = vm_pop(f);
            PyObject *d = vm_pop(f);
            if (!d || d->kind != PY_DICT || !dict_update_from((PyDict *)d, src)) {
                vm_push(f, py_none());
                vm_raise_builtin(f, "TypeError", 9);
                break;
            }
            vm_push(f, d);
            break;
        }

        case OP_SET_EXTEND: {
            /* `{*a, 1}` — add what the iterable yields to the set being built. */
            PyObject *src = vm_pop(f);
            PyObject *set = vm_pop(f);
            if (!set_extend_from(set, src)) {
                vm_push(f, py_none());
                vm_raise_builtin(f, "TypeError", 9);
                break;
            }
            vm_push(f, set);
            break;
        }

        case OP_LIST_TO_TUPLE: {
            /* `(*a, 1)`: the literal was built as a list because the star's
             * element count is a run-time value; this is the tuple the source
             * actually asked for. */
            PyObject *lst = vm_pop(f);
            if (!lst || lst->kind != PY_LIST) {
                vm_push(f, py_none());
                vm_raise_builtin(f, "TypeError", 9);
                break;
            }
            PyList *l = (PyList *)lst;
            PyObject **items = l->len
                ? (PyObject **)py_arena_alloc((uint32_t)(l->len * sizeof(PyObject *)), 8) : 0;
            if (l->len && !items) { vm_raise_builtin(f, "MemoryError", 11); break; }
            for (uint16_t i = 0; i < l->len; i++) items[i] = l->items[i];
            vm_push(f, py_tuple_new(items, l->len));
            break;
        }

        case OP_RETURN_VALUE: {
            /* Pop return value from inner frame's own stack and hand it back
             * to py_call via the g_call_result bridge. py_call then pushes
             * the result onto the caller frame's stack itself.
             * A live try/finally block gets its say first: park the value and
             * jump into the handler, whose trailing RAISE turns back into this
             * return (see vm_run_finally). Before that the frame simply left,
             * so `try: return 1 finally: print('fin')` printed 1 and never
             * ran the finally body. */
            PyObject *ret = vm_pop(f);
            f->ret_pending = ret ? ret : py_none();
            f->ret_set = 1;
            if (!vm_run_finally(f)) break;
            f->ret_set = 0;
            f->ret_pending = 0;
            g_call_result = ret ? ret : py_none();
            g_last_exception = f->exc;
            /* exit frame loop */
            return 0;
        }

        case OP_BUILD_LIST: {
            PyList *l = (PyList *)py_list_new();
            /* The items sit on the stack left-to-right, so pop back into the
             * array by index — appending straight from vm_pop() reversed every
             * list literal (`[7, 8]` iterated as 8, 7). */
            PyObject **items = (PyObject **)py_arena_alloc(
                (uint32_t)(arg * sizeof(PyObject *)), 8);
            if (!items) { vm_push(f, (PyObject *)l); break; }
            for (int16_t i = (int16_t)(arg - 1); i >= 0; i--)
                items[i] = vm_pop(f);
            for (uint16_t i = 0; i < arg; i++)
                py_list_append(l, items[i]);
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
            /* arg = number of key/value pairs. They sit on the stack
             * left-to-right, so pop them back into an array and insert forward:
             * popping straight into py_dict_set() recorded every literal in
             * reverse order, and repr() then printed {'c': 3, 'a': 1, ...} for
             * {'a': 1, ..., 'c': 3}. */
            uint32_t n = (uint32_t)arg;
            PyObject **kv = (PyObject **)py_arena_alloc(n * 2 * 8, 8);
            for (int16_t i = (int16_t)(n - 1); i >= 0; i--) {
                PyObject *v = vm_pop(f);
                PyObject *k = vm_pop(f);
                if (kv) { kv[i * 2] = k; kv[i * 2 + 1] = v; }
                else    { py_dict_set(d, k, v); }
            }
            if (kv) {
                for (uint32_t i = 0; i < n; i++)
                    py_dict_set(d, kv[i * 2], kv[i * 2 + 1]);
            }
            vm_push(f, (PyObject *)d);
            break;
        }
        case OP_BUILD_SET: {
            /* `{a, b}` used to collect the items into a scratch array and then
             * push a *fresh empty* set, so every set literal came out empty
             * (print({'x'}) said "set()"). A set is the dict table without
             * values, so the items go straight into it. */
            PyObject **items = (PyObject **)py_arena_alloc(
                (uint32_t)(arg * sizeof(PyObject *)), 8);
            for (int16_t i = (int16_t)(arg - 1); i >= 0; i--)
                items[i] = vm_pop(f);
            PyObject *set = py_set_new();
            for (uint16_t i = 0; i < arg; i++)
                py_dict_set((PyDict *)set, items[i], 0);
            vm_push(f, set);
            break;
        }

        case OP_MAKE_FUNCTION: {
            /* stack: [d0 .. dn-1, code] → [function]. Used to be handed whatever
             * LOAD_CONST produced — for a `def` that was None, so every
             * function object carried a NULL code pointer. `arg` is the number of
             * default values pushed under the code object for `def f(a, b=1)`;
             * they are packed into a tuple so binding can fill a parameter the
             * call left out. */
            PyObject *code_obj = vm_pop(f);
            if (!code_obj || code_obj->kind != PY_CODE) {
                vm_raise_builtin(f, "TypeError", 9);
                break;
            }
            /* The code object sits on top; the defaults are under it, in
             * declaration order, so they are popped back-to-front. */
            PyObject *defaults = 0;
            if (arg) {
                PyObject **dv = (PyObject **)py_arena_alloc((uint32_t)arg * 8, 8);
                if (!dv) { vm_raise_builtin(f, "MemoryError", 11); break; }
                for (uint16_t i = 0; i < arg; i++) {
                    dv[(uint16_t)(arg - 1 - i)] = vm_pop(f);
                }
                defaults = py_tuple_new(dv, arg);
                if (!defaults) { vm_raise_builtin(f, "MemoryError", 11); break; }
            }
            PyObject *func = py_function_new((PyCode *)code_obj, f->globals);
            if (!func) { vm_raise_builtin(f, "MemoryError", 11); break; }
            ((PyFunction *)func)->defaults = defaults;
            /* Take the cells this body needs from the frame that defines it.
             * Without this a nested def could not see an enclosing local. */
            PyStr *missing = 0;
            PyObject *closure = vm_build_closure(f, (PyCode *)code_obj, &missing);
            if (missing) { vm_raise_name_error(f, missing); break; }
            if (closure) ((PyFunction *)func)->closure = closure;
            vm_push(f, func);
            break;
        }
        case OP_LOAD_BUILD_CLASS: {
            /* Marker only; the class body code object follows as LOAD_CONST.
             * It used to push the builtins dict, and OP_BUILD_CLASS then popped
             * it as the class namespace, so every class body left an extra
             * value on the operand stack. */
            break;
        }
        case OP_BUILD_CLASS: {
            /* Compiler stack: [body code][name][base]… with arg = base count.
             * The class body is a real code object now: it runs in a fresh
             * namespace dict, and whatever it binds becomes the class dict.
             * Before this the body was not compiled at all, so `class Point:
             * x = 1` produced a class with no attributes and no methods. */
            PyObject *bs[8];
            uint16_t nb = arg;
            if (nb > 8) nb = 8;
            for (uint16_t i = 0; i < nb; i++) bs[i] = vm_pop(f);
            for (uint16_t i = nb; i < arg; i++) (void)vm_pop(f);   /* discard extras */
            PyObject *name = vm_pop(f);
            PyObject *body = vm_pop(f);
            PyObject *base = (nb > 0) ? bs[nb - 1] : py_none();    /* first written base */
            PyStr *cname = (name && name->kind == PY_STR)
                         ? (PyStr *)name
                         : (PyStr *)py_str_new((const uint8_t *)"class", 5);
            PyClass *cls = (PyClass *)py_class_new(cname, base);
            if (!cls) { vm_raise_builtin(f, "MemoryError", 11); break; }

            PyDict *ns = (PyDict *)py_dict_new();
            if (!ns) { vm_raise_builtin(f, "MemoryError", 11); break; }
            /* The body may read an enclosing function's locals
             * (`def make(n): class L: tag = n`), so it needs a closure too. */
            PyStr *cmissing = 0;
            PyObject *cclosure = (body && body->kind == PY_CODE)
                               ? vm_build_closure(f, (PyCode *)body, &cmissing) : 0;
            if (cmissing) { vm_raise_name_error(f, cmissing); break; }
            if (body && body->kind == PY_CODE) {
                PyFrame *bf = vm_make_frame((PyCode *)body, f->globals, f->builtins);
                if (!bf) {                               /* frame stack exhausted */
                    if (g_last_exception) f->exc = g_last_exception;
                    break;
                }
                bf->ns = (PyObject *)ns;
                bf->closure = cclosure;
                g_call_result = 0;
                py_vm_run_frame(bf);
                g_frame_top--;
                if (bf->exc) {
                    /* A failing class body aborts the `class` statement and the
                     * exception belongs to the frame that executed it. */
                    f->exc = bf->exc;
                    g_last_exception = bf->exc;
                    g_call_result = 0;
                    break;
                }
                g_call_result = 0;
            }
            /* Copy the namespace into the class dict. `__classcell__` style
             * bookkeeping does not exist here, so every binding is a plain
             * attribute or method. */
            uint32_t n = py_dict_len(ns);
            for (uint32_t i = 0; i < n; i++) {
                PyObject *k = py_dict_key_at(ns, i);
                if (!k) continue;
                py_dict_set((PyDict *)cls->attrs, k, py_dict_get(ns, k));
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
            /* arg = number of values on the stack: 0 = bare `raise`, 1 = exc.
             * A bare `raise` re-raises whatever is already live, which is what
             * the `finally`/re-raise path relies on; with nothing live it is a
             * RuntimeError as in CPython. */
            PyObject *exc = 0;
            if (arg >= 1) exc = vm_pop(f);
            if (!exc) exc = g_last_exception;
            if (!exc) {
                exc = py_exception_new(
                    (PyClass *)py_dict_get(
                        (PyDict *)f->builtins,
                        (PyObject *)py_str_new((const uint8_t *)"RuntimeError", 12)),
                    py_tuple_new(0, 0));
            }
            f->exc = exc;
            g_last_exception = exc;
            /* Give the frame's own handler blocks a chance before leaving. */
            if (vm_unwind(f) < 0) return -1;
            break;
        }

        case OP_RERAISE: {
            /* Tail of a finally body. The handler path was entered either by an
             * exception (a value was pushed for this slot) or by a `return`
             * (a None placeholder was pushed). Whoever is parking a return
             * decides which: with ret_set up this continues the return once no
             * outer finally is left, otherwise it re-raises what was carried. */
            PyObject *carried = vm_pop(f);
            if (f->ret_set) {
                if (!vm_run_finally(f)) break;
                PyObject *rv = f->ret_pending ? f->ret_pending : py_none();
                f->ret_set = 0;
                f->ret_pending = 0;
                g_call_result = rv;
                g_last_exception = 0;
                return 0;
            }
            /* A pending `break` / `continue`: the finally body has run, so
             * either enter the next outer finally or land on the parked
             * offset. A `return` inside that finally body wins over the jump —
             * ret_set is tested first, which is CPython's rule too. */
            if (f->jump_set) {
                if (!vm_run_finally(f)) break;
                uint16_t tgt = f->jump_target;
                f->jump_set = 0;
                f->jump_target = 0;
                f->ip = code_get_bc(f->code) + tgt;
                break;
            }
            PyObject *exc = carried;
            if (!exc) exc = g_last_exception;
            if (!exc) {
                exc = py_exception_new(
                    (PyClass *)py_dict_get(
                        (PyDict *)f->builtins,
                        (PyObject *)py_str_new((const uint8_t *)"RuntimeError", 12)),
                    py_tuple_new(0, 0));
            }
            f->exc = exc;
            g_last_exception = exc;
            if (vm_unwind(f) < 0) return -1;
            break;
        }

        default:
            /* Unknown opcode — treat as fatal */
            f->exc = py_none();
            return -2;
        }

        /* An exception raised during dispatch unwinds to the innermost
         * `try:` block; only when the frame has none left does it escape. */
        if (f->exc) {
            if (vm_unwind(f) < 0) return -1;
        }
    }
}

/* -------------------------------------------------------------------------
 * VM public API
 * ------------------------------------------------------------------------- */

static PyFrame *g_main_frame;   /* currently executing (NULL if none) */

void py_vm_init(void) {
    py_arena_init();
    py_arena_clear_oom();

    /* Build default builtins dict */
    g_default_builtins = py_dict_new();
    PyDict *bd = (PyDict *)g_default_builtins;

    /* True / False / None as builtins */
    py_dict_set(bd, (PyObject *)py_str_new((const uint8_t *)"True", 4),  py_true());
    py_dict_set(bd, (PyObject *)py_str_new((const uint8_t *)"False", 5), py_false());
    py_dict_set(bd, (PyObject *)py_str_new((const uint8_t *)"None", 4),  py_none());

    /* Exception classes. `raise X` / `except X` need X to actually exist in
     * builtins; before this only RuntimeError was registered, so every other
     * `except` clause evaluated an undefined name (None) and matched nothing.
     * All of them derive from Exception and carry a `__exception__` marker so
     * calling the class builds a real exception object (see py_call). */
    static const char *exc_names[] = {
        "Exception", "BaseException", "RuntimeError", "ValueError", "TypeError",
        "IndexError", "KeyError", "NameError", "AttributeError",
        "ZeroDivisionError", "ArithmeticError", "OverflowError",
        "AssertionError", "MemoryError",
        "StopIteration", "NotImplementedError", 0
    };
    PyStr *exc_mark = (PyStr *)py_str_new((const uint8_t *)"__exception__", 13);
    PyObject *exc_base = 0;
    for (uint16_t i = 0; exc_names[i]; i++) {
        const char *p = exc_names[i];
        PyStr *n = (PyStr *)py_str_new((const uint8_t *)p, str_len(p));
        PyObject *base = (i == 0) ? 0 : exc_base;
        PyObject *cls = py_class_new(n, base);
        py_set_attr(cls, exc_mark, py_true());
        py_dict_set(bd, (PyObject *)n, cls);
        if (!exc_base) exc_base = cls;
    }

    /* Install each builtin function */
    for (uint16_t i = 0; builtin_table[i].name; i++) {
        const char *p = builtin_table[i].name;
        uint16_t l = str_len(p);
        PyStr *n = (PyStr *)py_str_new((const uint8_t *)p, l);
        PyObject *bn = py_builtin_new(n, builtin_table[i].fn);
        py_dict_set(bd, (PyObject *)n, bn);
    }

    /* Reserve the OOM fallback now, while the arena is still empty: raising
     * MemoryError must never depend on a successful allocation. The names are
     * cached here as well, so vm_raise_builtin() does not build one either. */
    for (unsigned i = 0; i < sizeof(g_exc_names) / sizeof(g_exc_names[0]); i++)
        g_exc_names[i].key = (PyStr *)py_str_new((const uint8_t *)g_exc_names[i].name,
                                                 g_exc_names[i].len);
    {
        PyStr *mk = exc_name_key("MemoryError", 11);
        PyObject *mcls = mk ? py_dict_get((PyDict *)g_default_builtins, (PyObject *)mk) : 0;
        PyObject *margs = py_tuple_new(0, 0);
        if (mcls && margs) g_oom_exc = py_exception_new((PyClass *)mcls, margs);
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
    /* Everything above lived on the arena that was just reset; vm_install()
     * rebuilds both the name cache and the OOM fallback. */
    g_oom_exc = 0;
    for (unsigned i = 0; i < sizeof(g_exc_names) / sizeof(g_exc_names[0]); i++)
        g_exc_names[i].key = 0;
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
    code->nfreevars  = 0;
    code->nargs      = 0;
    code->vararg     = 0xFFFF;
    code->kwarg      = 0xFFFF;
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

/* -------------------------------------------------------------------------
 * py_vm_exec_blob — run the flat code object the Rust compiler produces.
 *
 * Layout (little endian, same as compiler::build_code_obj):
 *   [bc_len u32][nconsts u16][nnames u16][nvarnames u16][nargs u16]
 *   [vararg u16][kwarg u16]   — local slots for `*args` / `**kwargs`, 0xFFFF = none
 *   [ncellvars u16][nfreevars u16]   — closure: captured locals / names taken
 *                                      from the enclosing frame
 *   [bytecode]
 *   [consts: tag u8 + payload]  tag 0=None 1=False 2=True 3=i64 4=f64 5=str(len u16 + bytes)
 *   [names: (len u16 + bytes)]  — serialised text, not pointers
 *   [varnames: same]
 *   [cellnames: same]
 *   [freenames: same]
 *
 * py_vm_exec only copies raw bytecode, so every LOAD_CONST read consts[0] out
 * of zeroed arena memory and every LOAD_NAME/STORE_NAME cast a raw UTF-8
 * pointer to PyStr*. This loader materialises both tables into real objects.
 * ------------------------------------------------------------------------- */

static uint32_t rd_u32(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
static uint16_t rd_u16(const uint8_t *p) { return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8)); }
static uint64_t rd_u64(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--) v = (v << 8) | p[i];
    return v;
}

/* Size of the const table starting at `p`, or 0 when it runs past `end`. */
static uint32_t consts_span(const uint8_t *p, const uint8_t *end, uint16_t nconsts) {
    const uint8_t *cur = p;
    for (uint16_t i = 0; i < nconsts; i++) {
        if (cur >= end) return 0;
        uint8_t tag = *cur++;
        switch (tag) {
        case 0: case 1: case 2: break;
        case 3: case 4: if (cur + 8 > end) return 0; cur += 8; break;
        case 5: {
            if (cur + 2 > end) return 0;
            uint16_t l = rd_u16(cur);
            cur += 2;
            if (cur + l > end) return 0;
            cur += l;
            break;
        }
        case 6: {   /* nested code object: u32 byte length + the same layout */
            if (cur + 4 > end) return 0;
            uint32_t l = rd_u32(cur);
            cur += 4;
            if (cur + l > end) return 0;
            cur += l;
            break;
        }
        default: return 0;
        }
    }
    return (uint32_t)(cur - p);
}

/* Size of a (u16 len + bytes) table, or 0 when it runs past `end`. */
static uint32_t text_table_span(const uint8_t *p, const uint8_t *end, uint16_t count) {
    const uint8_t *cur = p;
    for (uint16_t i = 0; i < count; i++) {
        if (cur + 2 > end) return 0;
        uint16_t l = rd_u16(cur);
        cur += 2;
        if (cur + l > end) return 0;
        cur += l;
    }
    return (uint32_t)(cur - p);
}

/* Build a PyCode from one serialised code object. `def` bodies are shipped as
 * nested blobs inside their parent's constant table (tag 6), so this is called
 * recursively — `depth` keeps a hostile/corrupt blob from recursing forever. */
static PyCode *code_from_blob(const uint8_t *blob, uint32_t blob_len, int depth) {
    if (!blob || blob_len < 20 || depth > 8) return 0;
    uint32_t bc_len   = rd_u32(blob);
    uint16_t nconsts  = rd_u16(blob + 4);
    uint16_t nnames   = rd_u16(blob + 6);
    uint16_t nvarnames= rd_u16(blob + 8);
    uint16_t nargs    = rd_u16(blob + 10);
    uint16_t vararg   = rd_u16(blob + 12);
    uint16_t kwarg    = rd_u16(blob + 14);
    uint16_t ncell    = rd_u16(blob + 16);
    uint16_t nfree    = rd_u16(blob + 18);

    /* A signature's `*args` / `**kwargs` slot is the varname index the packer
     * writes; anything else would address a local this code cannot have. */
    if (vararg != 0xFFFF && vararg >= nvarnames) return 0;
    if (kwarg != 0xFFFF && kwarg >= nvarnames) return 0;
    /* A frame only has PY_LOCAL_SIZE cells; a blob claiming more is corrupt. */
    if (ncell > PY_LOCAL_SIZE) return 0;

    const uint8_t *end = blob + blob_len;
    const uint8_t *const_tab = blob + 20 + bc_len;
    if (const_tab > end) return 0;
    uint32_t consts_bytes = consts_span(const_tab, end, nconsts);
    if (nconsts && consts_bytes == 0) return 0;
    const uint8_t *name_tab = const_tab + consts_bytes;
    uint32_t names_bytes = text_table_span(name_tab, end, nnames);
    if (nnames && names_bytes == 0) return 0;
    const uint8_t *var_tab = name_tab + names_bytes;
    uint32_t vars_bytes = text_table_span(var_tab, end, nvarnames);
    if (nvarnames && vars_bytes == 0) return 0;
    (void)vars_bytes;
    const uint8_t *cell_tab = var_tab + vars_bytes;
    uint32_t cell_bytes = text_table_span(cell_tab, end, ncell);
    if (ncell && cell_bytes == 0) return 0;
    const uint8_t *free_tab = cell_tab + cell_bytes;
    uint32_t free_bytes = text_table_span(free_tab, end, nfree);
    if (nfree && free_bytes == 0) return 0;
    (void)free_bytes;

    uint32_t slots = (uint32_t)nconsts + nnames + nvarnames + ncell + nfree;
    PyCode *code = (PyCode *)py_arena_alloc(sizeof(PyCode) + bc_len + slots * sizeof(PyObject *), 8);
    if (!code) return 0;
    code->ob.kind   = PY_CODE;
    code->bc_len    = bc_len;
    code->nconsts   = nconsts;
    code->nnames    = nnames;
    code->nvarnames = nvarnames;
    code->ncellvars = ncell;
    code->nfreevars = nfree;
    code->nargs     = nargs;
    code->vararg    = vararg;
    code->kwarg     = kwarg;

    uint8_t *bc_dst = (uint8_t *)(code + 1);
    for (uint32_t i = 0; i < bc_len; i++) bc_dst[i] = blob[20 + i];

    PyObject **cst = code_get_consts(code);
    const uint8_t *cur = const_tab;
    for (uint16_t i = 0; i < nconsts; i++) {
        uint8_t tag = *cur++;
        PyObject *o = 0;
        switch (tag) {
        case 0: o = py_none(); break;
        case 1: o = py_false(); break;
        case 2: o = py_true(); break;
        case 3: {
            uint64_t raw = rd_u64(cur);
            int64_t v;
            for (int b = 0; b < 8; b++) ((uint8_t *)&v)[b] = (uint8_t)(raw >> (8 * b));
            cur += 8;
            o = py_int_new(v);
            break;
        }
        case 4: {
            uint64_t raw = rd_u64(cur);
            double dv;
            for (int b = 0; b < 8; b++) ((uint8_t *)&dv)[b] = (uint8_t)(raw >> (8 * b));
            cur += 8;
            o = py_float_new(dv);
            break;
        }
        case 5: {
            uint16_t l = rd_u16(cur);
            cur += 2;
            o = py_str_new(cur, l);
            cur += l;
            break;
        }
        case 6: {
            uint32_t l = rd_u32(cur);
            cur += 4;
            PyCode *sub = code_from_blob(cur, l, depth + 1);
            cur += l;
            o = (PyObject *)sub;
            break;
        }
        default: return 0;
        }
        if (!o) return 0;
        cst[i] = o;
    }

    PyObject **nms = code_get_names(code);
    cur = name_tab;
    for (uint16_t i = 0; i < nnames; i++) {
        uint16_t l = rd_u16(cur);
        cur += 2;
        nms[i] = py_str_new(cur, l);
        cur += l;
        if (!nms[i]) return 0;
    }
    PyObject **vns = code_get_varnames(code);
    cur = var_tab;
    for (uint16_t i = 0; i < nvarnames; i++) {
        uint16_t l = rd_u16(cur);
        cur += 2;
        vns[i] = py_str_new(cur, l);
        cur += l;
        if (!vns[i]) return 0;
    }
    PyObject **cns = code_get_cellnames(code);
    cur = cell_tab;
    for (uint16_t i = 0; i < ncell; i++) {
        uint16_t l = rd_u16(cur);
        cur += 2;
        cns[i] = py_str_new(cur, l);
        cur += l;
        if (!cns[i]) return 0;
    }
    PyObject **fns = code_get_freenames(code);
    cur = free_tab;
    for (uint16_t i = 0; i < nfree; i++) {
        uint16_t l = rd_u16(cur);
        cur += 2;
        fns[i] = py_str_new(cur, l);
        cur += l;
        if (!fns[i]) return 0;
    }
    return code;
}

int32_t py_vm_exec_blob(const uint8_t *blob, uint32_t blob_len, PyObject *globals) {
    PyCode *code = code_from_blob(blob, blob_len, 0);
    if (!code) return -1;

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
