/**
 * nus-python - C-side core for Novus OS apps crate.
 *
 * A MicroPython-level bytecode VM with object model, GC and arena allocator.
 * Compiles with -ffreestanding -fno-builtin -nostdlib (no standard C lib).
 * Links into novuslib_rs.lib alongside Rust objects.
 */

#ifndef PY_NUS_H
#define PY_NUS_H

#include <stdint.h>
#include <stddef.h>

/* -------------------------------------------------------------------------
 * Compile-time configuration
 * ------------------------------------------------------------------------- */

/* Object arena. Bump-allocated, never compacted: PyObject carries no size
 * field, so an object can be neither moved nor skipped by a copying/mark-sweep
 * collector. Anything the arena drops while a program runs is therefore lost
 * for good, so there is no reclaim step at all — when the arena is full the
 * allocation fails and the VM raises MemoryError.
 *
 * The size stays at 256 KiB on purpose: this buffer is zero-filled static data
 * in the boot image (out/NOVUS.EFI grew by exactly the delta when it was tried
 * at 2 MiB), and that image has to fit the ESP / FAT16 install template. */
#define PY_ARENA_BYTES   (256 * 1024)  /* 256 KiB object arena */
#define PY_STACK_SIZE    64            /* per-frame operand stack */
#define PY_LOCAL_SIZE    32            /* per-frame local variables */
#define PY_FRAME_DEPTH   32            /* max nested function calls */
#define PY_DICT_INIT_CAP 16            /* dict initial bucket count */
#define PY_MAX_CONSTS    256           /* constants per code object */
#define PY_MAX_NAMES     256           /* names per code object */
#define PY_MAX_VARNAMES  256           /* varnames per code object */

/* -------------------------------------------------------------------------
 * Object kinds
 * ------------------------------------------------------------------------- */

typedef enum {
    PY_NONE       = 0,
    PY_BOOL       = 1,
    PY_INT        = 2,
    PY_FLOAT      = 3,
    PY_STR        = 4,
    PY_LIST       = 5,
    PY_TUPLE      = 6,
    PY_DICT       = 7,
    PY_SET        = 8,
    PY_FUNCTION   = 9,
    PY_CLASS      = 10,
    PY_INSTANCE   = 11,
    PY_MODULE     = 12,
    PY_EXCEPTION  = 13,
    PY_CODE       = 14,
    PY_BUILTIN_FN = 15,
    PY_ITER       = 16,   /* iteration cursor over a list / tuple / str */
    PY_BOUND_METHOD = 17, /* builtin method bound to a container / str receiver */
} PyKind;

/* Selector carried by a PyBoundMethod. The id is what the call site switches
 * on, so a method dispatch costs one compare instead of a name lookup. */
typedef enum {
    PYBM_NONE = 0,
    /* list */
    PYBM_LIST_APPEND, PYBM_LIST_EXTEND, PYBM_LIST_INSERT, PYBM_LIST_POP,
    PYBM_LIST_REMOVE, PYBM_LIST_CLEAR, PYBM_LIST_INDEX, PYBM_LIST_COUNT,
    PYBM_LIST_REVERSE, PYBM_LIST_COPY, PYBM_LIST_SORT,
    /* dict */
    PYBM_DICT_GET, PYBM_DICT_KEYS, PYBM_DICT_VALUES, PYBM_DICT_ITEMS,
    PYBM_DICT_POP, PYBM_DICT_SETDEFAULT, PYBM_DICT_UPDATE, PYBM_DICT_CLEAR,
    PYBM_DICT_COPY,
    /* str */
    PYBM_STR_SPLIT, PYBM_STR_STRIP, PYBM_STR_LSTRIP, PYBM_STR_RSTRIP,
    PYBM_STR_UPPER, PYBM_STR_LOWER, PYBM_STR_REPLACE, PYBM_STR_STARTSWITH,
    PYBM_STR_ENDSWITH, PYBM_STR_JOIN, PYBM_STR_FIND, PYBM_STR_INDEX,
    PYBM_STR_COUNT,
    PYBM_STR_ISDIGIT, PYBM_STR_ISALPHA, PYBM_STR_ISSPACE, PYBM_STR_TITLE,
    /* set */
    PYBM_SET_ADD, PYBM_SET_DISCARD, PYBM_SET_REMOVE, PYBM_SET_CLEAR,
    PYBM_SET_COPY, PYBM_SET_UPDATE,
} PyBoundMethodId;

/* Sentinel in PyBoundMethod.meth: the receiver's class supplied a Python
 * function, so the call goes through call_user_function() with `self` as the
 * first argument instead of one of the builtin method tables. */
#define PYBM_USER 0xFFFFu

/* -------------------------------------------------------------------------
 * Packed structures to avoid Rust/C alignment drift
 * ------------------------------------------------------------------------- */

#pragma pack(push, 1)

/* All PyObject heads begin with this */
typedef struct _py_obj {
    uint8_t  kind;     /* PyKind enum value */
    uint8_t  mark;     /* GC mark bit */
    uint16_t refcnt;   /* simple refcount */
} PyObject;

/* Singleton marker for None / True / False */
extern PyObject *PY_NONE_OBJ;
extern PyObject *PY_TRUE_OBJ;
extern PyObject *PY_FALSE_OBJ;

/* Integer */
typedef struct {
    PyObject ob;
    int64_t  value;
} PyInt;

/* Float (double precision) */
typedef struct {
    PyObject ob;
    double   value;
} PyFloat;

/* String (byte-oriented, FNV-1a hash precomputed) */
typedef struct {
    PyObject ob;
    uint16_t len;       /* byte length */
    uint16_t hash;      /* FNV-1a hash */
    uint8_t  data[];    /* flexible array member (C99) */
} PyStr;

/* List (resizable inside arena via realloc-like bump strategy) */
typedef struct {
    PyObject   ob;
    uint16_t   len;
    uint16_t   cap;
    PyObject **items;   /* points into arena */
} PyList;

/* Tuple (immutable, items stored inline after struct if small,
 * or referenced like list items for large tuples — we use referenced) */
typedef struct {
    PyObject   ob;
    uint16_t   len;
    uint16_t   _pad;     /* explicit padding to keep 8-byte pointer aligned */
    PyObject **items;    /* points into arena */
} PyTuple;

/* Dict: open-addressing hash table with linear probing.
 * The slot array is allocated separately: the arena is a bump allocator, so a
 * growing dict cannot extend the block it was created in. The old "slots
 * follow the struct" layout made dict_rehash copy a wider table over whatever
 * had been allocated next (observed: a dict key lookup returning an unrelated
 * int constant that had landed right after the dict). */
typedef struct {
    PyObject   ob;
    uint16_t   len;
    uint16_t   cap;
    PyObject **slots;    /* cap * 2 entries, arena-allocated */
    PyObject **order;    /* cap entries: live keys in insertion order */
    uint16_t   tombs;    /* tombstone slots currently in `slots` */
    uint16_t   _pad;
} PyDict;

/* Convenience macro: get pointer to dict's slot array */
#define PY_DICT_SLOTS(d) ((d)->slots)

/* Deleted-slot marker for the open-addressing table. Leaving a plain NULL
 * behind would end a linear-probe chain and hide every key that had been
 * inserted after the deleted one, so the lookup would report "missing" for a
 * key that is still there. A tombstone keeps the chain walkable and tells
 * insertion that it may reuse the slot. */
#define PY_DICT_TOMB ((PyObject *)(uintptr_t)1)

/* A slot key is "live" when it holds a real key (not empty, not a tombstone). */
#define PY_DICT_KEY_LIVE(k) ((k) != 0 && (k) != PY_DICT_TOMB)

/* Code object: compiled bytecode + metadata */
typedef struct {
    PyObject   ob;
    uint32_t   bc_len;       /* bytecode length in bytes */
    uint16_t   nconsts;      /* len of co_consts */
    uint16_t   nnames;       /* len of co_names */
    uint16_t   nvarnames;    /* len of co_varnames */
    uint16_t   ncellvars;    /* len of co_cellvars (locals captured by a nested def) */
    uint16_t   nfreevars;    /* len of co_freevars (names taken from the enclosing frame) */
    uint16_t   nargs;        /* positional parameter count (0 for module code) */
    uint16_t   vararg;       /* local slot for `*args`, 0xFFFF = signature has none */
    uint16_t   kwarg;        /* local slot for `**kwargs`, 0xFFFF = signature has none */
    /* Followed by: bytecode bytes, then consts[], names[], varnames[],
     * cellnames[] and freenames[] pointer arrays (see code_get_* in vm.c). */
} PyCode;

/* Function object (user-defined) */
typedef struct {
    PyObject   ob;
    PyObject  *code;         /* PyCode */
    PyObject  *globals;      /* PyDict */
    PyObject  *closure;      /* tuple of cell vars, or NULL */
    PyObject  *module;       /* module namespace, or NULL */
    PyObject  *defaults;     /* PyTuple of default values, or NULL when the
                              * signature has none. Entry i belongs to
                              * parameter (nargs - len) + i, i.e. the trailing
                              * parameters declared as `name=value`. */
    uint16_t   flags;        /* e.g. generator, async */
    uint16_t   _pad;
} PyFunction;

/* Class */
typedef struct {
    PyObject  ob;
    PyStr    *name;
    PyDict   *attrs;
    PyObject *base;          /* PyClass or NULL */
} PyClass;

/* Instance */
typedef struct {
    PyObject  ob;
    PyClass   *cls;
    PyDict    *attrs;
} PyInstance;

/* Module */
typedef struct {
    PyObject  ob;
    PyStr    *name;
    PyDict   *globals;
} PyModule;

/* Exception */
typedef struct {
    PyObject  ob;
    PyClass   *cls;
    PyObject  *args;         /* tuple */
} PyException;

/* Builtin function (C-implemented) */
typedef PyObject* (*PyBuiltinFn)(PyObject *args, uint16_t nargs);

typedef struct {
    PyObject     ob;
    PyStr       *name;
    PyBuiltinFn  fn;
    uint16_t     flags;
    uint16_t     _pad;
} PyBuiltin;

/* Iterator cursor. Kept as its own kind so a `for` loop needs a single operand
 * stack slot: OP_LOAD_NEXT replaces the iterable it is first handed with this
 * cursor and advances it in place (see vm.c). */
typedef struct {
    PyObject  ob;
    PyObject *src;    /* list / tuple / str being walked */
    uint16_t  idx;    /* next element index */
    uint16_t  _pad;
} PyIter;

/* A builtin method looked up on a container / str receiver: `lst.append` hands
 * back one of these instead of nothing. Before this py_get_attr() returned 0
 * for every non-class attribute, so `lst.append(1)` pushed a NULL, py_call()
 * turned it into None and the call quietly did nothing — the element was never
 * appended and no error was reported. */
typedef struct {
    PyObject  ob;
    PyObject *self;   /* receiver, borrowed from the attribute lookup */
    PyObject *fn;     /* PyFunction for a user method, NULL for a builtin one */
    uint16_t  meth;   /* PyBoundMethodId, PYBM_USER for a user method */
    uint16_t  _pad;
} PyBoundMethod;

#pragma pack(pop)

/* -------------------------------------------------------------------------
 * Bytecode opcodes (Python 3.12 simplified subset)
 * ------------------------------------------------------------------------- */

typedef enum {
    /* Constants & names */
    OP_LOAD_CONST       = 0x00,
    OP_LOAD_NAME        = 0x01,
    OP_STORE_NAME       = 0x02,
    OP_DELETE_NAME      = 0x03,

    /* Fast locals */
    OP_LOAD_FAST        = 0x04,
    OP_STORE_FAST       = 0x05,
    OP_DELETE_FAST      = 0x06,

    /* Globals */
    OP_LOAD_GLOBAL      = 0x07,
    OP_STORE_GLOBAL     = 0x08,
    OP_DELETE_GLOBAL    = 0x09,

    /* Closure */
    OP_LOAD_DEREF       = 0x0A,
    OP_STORE_DEREF      = 0x0B,

    /* Attributes */
    OP_LOAD_ATTR        = 0x0C,
    OP_STORE_ATTR       = 0x0D,
    OP_DELETE_ATTR      = 0x0E,

    /* Subscript */
    OP_LOAD_SUBSCR      = 0x0F,
    OP_STORE_SUBSCR     = 0x10,
    OP_DELETE_SUBSCR    = 0x11,

    /* Binary operations */
    OP_BINARY_ADD       = 0x12,
    OP_BINARY_SUB       = 0x13,
    OP_BINARY_MUL       = 0x14,
    OP_BINARY_DIV       = 0x15,
    OP_BINARY_MOD       = 0x16,
    OP_BINARY_FLOORDIV  = 0x17,
    OP_BINARY_POWER     = 0x18,
    OP_BINARY_AND       = 0x19,
    OP_BINARY_OR        = 0x1A,
    OP_BINARY_XOR       = 0x1B,
    OP_BINARY_LSHIFT    = 0x1C,
    OP_BINARY_RSHIFT    = 0x1D,

    /* Unary */
    OP_UNARY_NEG        = 0x1E,
    OP_UNARY_POS        = 0x1F,
    OP_UNARY_INVERT     = 0x20,
    OP_UNARY_NOT        = 0x21,

    /* Compare */
    OP_COMPARE_EQ       = 0x22,
    OP_COMPARE_NE       = 0x23,
    OP_COMPARE_LT       = 0x24,
    OP_COMPARE_LE       = 0x25,
    OP_COMPARE_GT       = 0x26,
    OP_COMPARE_GE       = 0x27,
    OP_COMPARE_IS       = 0x28,
    OP_COMPARE_ISNOT    = 0x29,
    OP_COMPARE_IN       = 0x2A,
    OP_COMPARE_NOTIN    = 0x2B,

    /* Control flow */
    OP_JUMP_ABSOLUTE    = 0x2C,
    OP_POP_JUMP_IF_FALSE = 0x2D,
    OP_POP_JUMP_IF_TRUE = 0x2E,

    /* Function calls */
    OP_CALL_FUNCTION    = 0x2F,
    OP_RETURN_VALUE     = 0x30,

    /* Building */
    OP_BUILD_LIST       = 0x31,
    OP_BUILD_TUPLE      = 0x32,
    OP_BUILD_DICT       = 0x33,
    OP_BUILD_SET        = 0x34,
    OP_MAKE_FUNCTION    = 0x35,
    OP_LOAD_BUILD_CLASS = 0x36,
    OP_BUILD_CLASS      = 0x37,

    /* Stack manipulation */
    OP_POP_TOP          = 0x38,
    OP_DUP_TOP          = 0x39,
    OP_ROT_TWO          = 0x3A,
    OP_ROT_THREE        = 0x3B,

    /* Import */
    OP_IMPORT_NAME      = 0x3C,

    /* Exception handling */
    OP_RAISE_VARARGS    = 0x3D,

    /* Extended opcodes — the Rust compiler has emitted these from the start
     * (see apps/src/py/bc.rs) but the C VM had no case for them, so any
     * `for` loop hit the "unknown opcode" path and killed the whole run. */
    OP_SETUP_FINALLY    = 0x3E,
    OP_POP_FINALLY      = 0x3F,
    OP_POP_JUMP_IF_NONE = 0x40,
    OP_POP_JUMP_IF_NOT_NONE = 0x41,
    OP_JUMP_IF_FALSE_OR_POP = 0x42,
    OP_JUMP_IF_TRUE_OR_POP  = 0x43,
    OP_JUMP_IF_NOT_NONE_OR_POP = 0x44,
    OP_JUMP_IF_NONE_OR_POP     = 0x45,
    OP_PRECALL          = 0x46,
    OP_CALL_METHOD      = 0x47,
    OP_KW_NAMES         = 0x48,
    OP_LOAD_NEXT        = 0x49,
    /* `except ValueError as e:` has to ask "does this exception match that
     * class?" — without an opcode for it the compiler could only run every
     * handler unconditionally. Stack: [exc, cls] -> [exc, bool]. */
    OP_EXCEPT_MATCH     = 0x4A,
    /* Both `try:` flavours used to be pushed as SETUP_FINALLY, so the VM could
     * not tell "run this handler when an exception happens" (except) from
     * "run this body on the way out, whatever the reason" (finally). A return
     * inside the protected region therefore left the frame before the finally
     * body ever ran. The except setup now has its own opcode and the block
     * records what kind it is. */
    OP_SETUP_EXCEPT     = 0x4B,
    /* Trailing re-raise of a finally body. It has to be its own opcode: the
     * same body is emitted twice (normal path and handler path), and on the
     * handler path a parked `return` turns this instruction back into the real
     * return. A user `raise` inside the finally body must never be confused
     * with it — `try: return 1 finally: raise X` has to propagate X. */
    OP_RERAISE          = 0x4C,
    /* `break` / `continue` that has to leave a `try:` on the way out. A plain
     * JUMP_ABSOLUTE would drop the block stack, so the finally body between the
     * statement and the loop never ran (`for ...: try: break finally: print`
     * printed nothing). This opcode parks the landing offset in the frame and
     * walks the blocks exactly like a return does; the finally body's trailing
     * RERAISE then turns back into the jump once no finally block is left. */
    OP_JUMP_UNWIND      = 0x4D,
    /* Call with keyword arguments (`print(x, end='')`, `f(b=2)`). The parser
     * used to leave `name=` on the token stream, so the statement failed to
     * parse and the whole line disappeared. Operand packs `npos | nkw << 8`;
     * the stack holds func, the positional values, the keyword values, then one
     * name string per keyword. */
    OP_CALL_FUNCTION_KW = 0x4E,
    /* `*expr` / `**expr` unpacking in a call. The compiler builds the argument
     * list and the keyword dict on the stack instead of counting them at
     * compile time, because how many values a star contributes is only known
     * at run time. Stack: [list, iterable] → [list] extends the list in place
     * with every element of the iterable. */
    OP_LIST_EXTEND      = 0x4F,
    /* [dict, mapping] → [dict] merges the mapping in place, keeping insertion
     * order; a duplicated key is a TypeError like CPython's "got multiple
     * values for keyword argument". */
    OP_DICT_MERGE       = 0x50,
    /* The unpacking call itself. Stack: [func, args-list, kwargs-dict-or-None]
     * → [result]. */
    OP_CALL_FUNCTION_EX = 0x51,
    /* `*expr` inside a set literal `{*a, 1}`. A set has no insertion order to
     * preserve, so this only needs the elements: [set, iterable] → [set]. */
    OP_SET_EXTEND       = 0x52,
    /* `(*a, 1)` — the star forces the literal to be built as a list (its
     * element count is a run-time value), and this turns that list into the
     * tuple the source asked for. Stack: [list] → [tuple]. */
    OP_LIST_TO_TUPLE    = 0x53,
    /* `{**a, 'b': 1}` merges a mapping into a dict *literal*. Different rules
     * from OP_DICT_MERGE on purpose: CPython lets a literal override an
     * earlier key (`{**{'a':1}, 'a':2}` is {'a': 2}) and allows non-string
     * keys, whereas a call argument may name a parameter twice only as an
     * error. Stack: [dict, mapping] → [dict]. */
    OP_DICT_UPDATE      = 0x54,
    /* `del x` for a captured variable. A cell that is already empty stays
     * empty (deleting twice is a NameError, like CPython). */
    OP_DELETE_DEREF     = 0x55,
    /* Unpacking store (`a, b = ...`, `for k, v in ...`): arg is the element
     * count; pops one sequence and pushes its items in reverse so the stores
     * that follow pop them left to right. Length mismatch is a ValueError. */
    OP_UNPACK_SEQUENCE  = 0x56,
    /* `[e for ...]`. The accumulator list is already on the stack, every open
     * comprehension clause contributes one iterator cursor above it, and this
     * appends the value on top to that list. Arg = the number of cursors, i.e.
     * how many slots below the top the list sits once the value is popped —
     * which is also why a nested comprehension needs no separate opcode.
     * Stack: [acc, cursor x arg, value] -> [acc, cursor x arg]. */
    OP_LIST_COMP_APPEND = 0x57,
    /* Same for `{e for ...}`: adds the value to the accumulator set. */
    OP_SET_COMP_ADD     = 0x58,
    /* `{k: v for ...}`: assigns key -> value in the accumulator dict.
     * Stack: [acc, cursor x arg, key, value] -> [acc, cursor x arg]. */
    OP_DICT_COMP_SET    = 0x59,
    /* `x[a:b:c]`. There was no slice form at all: the parser stopped at the
     * ':' and re-synced past it, so `l[1:3]` compiled to `l[1]` and `s[:5]`
     * asked for `s[None]` — every slice silently returned a wrong value. The
     * compiler pushes the object and then the parts that were actually
     * spelled; the operand's low three bits say which of lower / upper / step
     * are on the stack, in that order. */
    OP_LOAD_SLICE       = 0x5A,
} PyOpcode;

/* Kinds of block pushed by OP_SETUP_FINALLY / OP_SETUP_EXCEPT. */
#define PY_BLOCK_EXCEPT   0
#define PY_BLOCK_FINALLY  1

/* -------------------------------------------------------------------------
 * Frame — interpreter state
 * ------------------------------------------------------------------------- */

#define PY_BLOCK_DEPTH   8             /* nested try/except/finally per frame */

/* One entry of the frame's block stack: where to resume when an exception is
 * raised, and how far to cut the operand stack back (CPython's excepthandler
 * block). SETUP_FINALLY pushes one, POP_FINALLY pops one. */
typedef struct {
    uint16_t sp;       /* operand stack level to restore */
    uint16_t target;   /* bytecode offset of the handler */
    uint8_t  kind;     /* PY_BLOCK_EXCEPT / PY_BLOCK_FINALLY */
} PyBlock;

typedef struct {
    PyObject   *locals[PY_LOCAL_SIZE];
    PyObject   *globals;       /* PyDict */
    PyObject   *builtins;      /* PyDict */
    PyCode     *code;          /* PyCode */
    PyObject   *stack[PY_STACK_SIZE];
    uint8_t    *ip;            /* instruction pointer (points into code->bytecode) */
    uint16_t    sp;            /* stack pointer (index into stack[]) */
    uint16_t    nexti;         /* next instruction index */
    PyObject   *exc;           /* current exception or NULL */
    PyBlock     blocks[PY_BLOCK_DEPTH];
    uint8_t     nblocks;       /* live entries in blocks[] */
    /* A `return` inside a try/finally cannot leave the frame immediately: the
     * finally body still has to run. OP_RETURN_VALUE parks the value here and
     * jumps into the handler; the handler's trailing re-raise turns back into
     * the actual return once no finally block is left (see vm.c). */
    PyObject   *ret_pending;
    uint8_t     ret_set;
    /* Same idea for `break` / `continue` leaving a `try:`: OP_JUMP_UNWIND parks
     * the landing offset here, runs the finally bodies in between, and the last
     * RERAISE resumes the jump instead of returning or re-raising. */
    uint16_t    jump_target;
    uint8_t     jump_set;
    /* Closure support. A local that a nested `def` / `class` reads cannot live
     * in locals[]: the defining frame is gone by the time the inner function
     * runs. Those locals are "cells" — one-slot lists shared by every frame
     * that captured them (see vm.c). `cells[]` is indexed like co_cellvars,
     * `closure` is the tuple handed in by the enclosing frame and is indexed
     * like co_freevars. */
    PyObject   *closure;
    PyObject   *cells[PY_LOCAL_SIZE];
    /* Class body namespace. A `class` body is its own code object, and its
     * assignments must land in a fresh dict instead of the module globals —
     * LOAD_NAME / STORE_NAME / DELETE_NAME talk to this when it is set. */
    PyObject   *ns;
} PyFrame;

/* -------------------------------------------------------------------------
 * Arena public API (arena.c)
 * ------------------------------------------------------------------------- */

void   py_arena_init(void);
void  *py_arena_alloc(uint32_t size, uint32_t align);
void   py_arena_reset(void);
uint32_t py_arena_used(void);
uint32_t py_arena_cap(void);

/* Set when an allocation could not be served (arena full). The VM turns it
 * into MemoryError at the next instruction boundary, so a script that runs out
 * of object memory stops with an exception instead of running on NULLs. */
int    py_arena_oom(void);
void   py_arena_clear_oom(void);

/* -------------------------------------------------------------------------
 * Object model public API (obj.c)
 * ------------------------------------------------------------------------- */

/* Singletons (call py_arena_init first!) */
PyObject *py_none(void);
PyObject *py_true(void);
PyObject *py_false(void);

/* Constructors */
PyObject *py_int_new(int64_t n);
PyObject *py_float_new(double d);
PyObject *py_str_new(const uint8_t *buf, uint16_t len);
PyObject *py_bool_new(int b);          /* returns py_true/py_false or py_none */
PyObject *py_list_new(void);
PyObject *py_dict_new(void);
PyObject *py_tuple_new(PyObject **items, uint16_t len);
PyObject *py_set_new(void);
PyObject *py_code_new(const uint8_t *bc, uint32_t bc_len,
                      PyObject **consts, uint16_t nconsts,
                      PyObject **names, uint16_t nnames,
                      PyObject **varnames, uint16_t nvarnames);
PyObject *py_function_new(PyCode *code, PyObject *globals);
PyObject *py_class_new(PyStr *name, PyObject *base);
PyObject *py_instance_new(PyClass *cls);
PyObject *py_module_new(PyStr *name);
PyObject *py_exception_new(PyClass *cls, PyObject *args);
PyObject *py_builtin_new(PyStr *name, PyBuiltinFn fn);
PyObject *py_bound_method_new(PyObject *self, uint16_t meth);
/* An instance method: `p.total` answers with this instead of the raw function,
 * so the call site can supply `p` as the implicit first argument. */
PyObject *py_bound_method_new_fn(PyObject *self, PyObject *fn);

/* Exception matching for `except <cls>`: `cls` may be a class or a tuple of
 * classes; the raised object may be a PyException or a bare class (from
 * `raise SomeClass`). Base chains are walked, then names are compared so two
 * independently created classes with the same name still match. */
int py_exception_matches(PyObject *exc, PyObject *cls);

/* Iteration (list / tuple / str). py_iter_new returns NULL for a kind that
 * cannot be walked; py_iter_next returns NULL once the sequence is exhausted. */
PyObject *py_iter_new(PyObject *src);
PyObject *py_iter_next(PyObject *iter);

/* Object identity */
uint8_t py_kind(PyObject *o);
int     py_is_truthy(PyObject *o);
int     py_eq(PyObject *a, PyObject *b);
int     py_ne(PyObject *a, PyObject *b);
int     py_cmp(PyObject *a, PyObject *b);  /* -1, 0, 1 */
int     py_is_instance(PyObject *obj, PyObject *cls);

/* Reference counting */
void    py_inc_ref(PyObject *o);
void    py_dec_ref(PyObject *o);

/* String */
uint16_t py_str_hash(const uint8_t *buf, uint16_t len);

/* List ops */
int     py_list_append(PyList *list, PyObject *item);
PyObject *py_list_get(PyList *list, int64_t idx);
int     py_list_set(PyList *list, int64_t idx, PyObject *item);
PyObject *py_list_pop(PyList *list);
PyObject *py_list_len(PyList *list);  /* returns PyInt */

/* Dict ops (open-addressing) */
PyObject *py_dict_get(PyDict *dict, PyObject *key);
int     py_dict_set(PyDict *dict, PyObject *key, PyObject *val);
int     py_dict_has(PyDict *dict, PyObject *key);
int     py_dict_del(PyDict *dict, PyObject *key);
/* Drop every entry but keep the allocated table (list.clear / set.clear /
 * dict.clear). Rebuilds in place so an existing dict keeps its identity. */
void    py_dict_clear(PyDict *dict);
uint16_t py_dict_len(PyDict *dict);
/* The i-th live key in insertion order (0 when i is past the end). Iteration
 * for repr/json must use this rather than the bucket array: bucket order is a
 * hash artefact, and CPython has printed dicts in insertion order since 3.7. */
PyObject *py_dict_key_at(PyDict *dict, uint16_t i);

/* Attribute access */
PyObject *py_get_attr(PyObject *obj, PyStr *name);
int     py_set_attr(PyObject *obj, PyStr *name, PyObject *val);
/* `del obj.name`: removes the entry for real. The old call site stored a NULL
 * value (py_set_attr(obj, name, 0)), which left the key occupying a slot and
 * made a missing attribute indistinguishable from a deleted one. Returns 0 on
 * success, -1 when the attribute is absent or the type has no writable attrs. */
int     py_del_attr(PyObject *obj, PyStr *name);

/* Subscript */
PyObject *py_get_subscr(PyObject *obj, PyObject *key);
int     py_set_subscr(PyObject *obj, PyObject *key, PyObject *val);
/* `del obj[key]`: removes the entry (dict) or the element (list). Returns 0 on
 * success, -1 when the key/index is absent, -2 when the type has no deletion. */
int     py_del_subscr(PyObject *obj, PyObject *key);

/* Number ops */
PyObject *py_add(PyObject *a, PyObject *b);
PyObject *py_sub(PyObject *a, PyObject *b);
PyObject *py_mul(PyObject *a, PyObject *b);
PyObject *py_div(PyObject *a, PyObject *b);
PyObject *py_mod(PyObject *a, PyObject *b);
PyObject *py_floordiv(PyObject *a, PyObject *b);
PyObject *py_pow(PyObject *a, PyObject *b);
PyObject *py_neg(PyObject *a);

/* Numeric error reporting for the fallible operators.
 *
 * `**` and `<<`/`>>` can fail for reasons that are not "wrong operand type":
 * 0 ** -1 divides by zero, 2 ** 100 does not fit int64, 1 << -1 is an invalid
 * shift count. Returning NULL alone cannot tell those apart (the caller would
 * have said TypeError), and computing them anyway was undefined behaviour:
 * 0 ** -1 came back as INT64_MIN and 1 << -1 as INT64_MIN too. These helpers
 * hand back a code instead, and the VM raises the matching exception. */
#define PY_NUM_OK       0
#define PY_NUM_ZDIV     1   /* ZeroDivisionError */
#define PY_NUM_OVERFLOW 2   /* OverflowError (no bignum: result > int64) */
#define PY_NUM_TYPE     3   /* TypeError */
#define PY_NUM_COMPLEX  4   /* negative base, non-integer exponent */
#define PY_NUM_VALUE    5   /* ValueError (negative shift count) */

PyObject *py_pow_err(PyObject *a, PyObject *b, int *err);
PyObject *py_shift(PyObject *a, PyObject *b, int left, int *err);
PyObject *py_pos(PyObject *a);
PyObject *py_invert(PyObject *a);

/* Iteration helpers */
int     py_len(PyObject *o, int64_t *out);   /* returns 0 on success */
int     py_contains(PyObject *container, PyObject *item);

/* -------------------------------------------------------------------------
 * GC public API (gc.c)
 * ------------------------------------------------------------------------- */

void    py_gc_collect(void);
void    py_gc_mark_root(PyObject *root);
int     py_gc_should_collect(void);  /* true when arena > 80% used */

/* -------------------------------------------------------------------------
 * VM public API (vm.c)
 * ------------------------------------------------------------------------- */

void      py_vm_init(void);
void      py_vm_clear(void);
int32_t   py_vm_exec(const uint8_t *bc, uint32_t bc_len, PyObject *globals);
    /* Run the flat code object produced by the Rust compiler (bytecode plus
     * its consts/names/varnames tables). */
    int32_t   py_vm_exec_blob(const uint8_t *blob, uint32_t blob_len, PyObject *globals);
    /* Output sink used by print(); a host test may override it. */
    int64_t   py_out_write(const uint8_t *buf, uint64_t len);
int32_t   py_vm_eval(const uint8_t *bc, uint32_t bc_len);
PyObject *py_vm_get_last_exception(void);

#endif /* PY_NUS_H */
