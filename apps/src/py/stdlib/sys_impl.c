/**
 * nus-python sys module — skeleton.
 *
 * Compiles with -ffreestanding -fno-builtin -nostdlib.
 * Provides: version, platform, argv, path, modules dict, exit().
 * stdout/stderr are instance objects with a write() method.
 */

#include "../py.h"
#include <stdint.h>

/* -------------------------------------------------------------------------
 * Lazy singleton builders
 * ------------------------------------------------------------------------- */

static PyObject *sys_version_obj;
static PyObject *sys_platform_obj;
static PyObject *sys_argv_obj;
static PyObject *sys_path_obj;
static PyObject *sys_modules_obj;
static PyObject *sys_stdout_obj;
static PyObject *sys_stderr_obj;

static PyObject *py_sys_version(void) {
    if (!sys_version_obj) {
        sys_version_obj = py_str_new(
            (const uint8_t *)"nus-python 3.11 (MicroPython subset)", 37);
    }
    return sys_version_obj;
}

static PyObject *py_sys_platform(void) {
    if (!sys_platform_obj) {
        sys_platform_obj = py_str_new(
            (const uint8_t *)"novus-os", 8);
    }
    return sys_platform_obj;
}

static PyObject *py_sys_argv(void) {
    if (!sys_argv_obj) {
        sys_argv_obj = py_list_new();
        /* Leave argv empty — VM will populate when executing scripts */
    }
    return sys_argv_obj;
}

static PyObject *py_sys_path(void) {
    if (!sys_path_obj) {
        PyObject *list = py_list_new();
        PyObject *p = py_str_new(
            (const uint8_t *)"/Novus/lib/python3/", 19);
        py_list_append((PyList *)list, p);
        sys_path_obj = list;
    }
    return sys_path_obj;
}

static PyObject *py_sys_modules(void) {
    if (!sys_modules_obj) {
        sys_modules_obj = py_dict_new();
    }
    return sys_modules_obj;
}

/* -------------------------------------------------------------------------
 * exit(code) — raises SystemExit (we approximate with a None + a flag)
 * ------------------------------------------------------------------------- */

PyObject *py_sys_exit(PyObject *code) {
    /* In a real VM this would raise SystemExit exception.
     * For the freestanding stub, we just return code; the VM layer will
     * detect via return convention. */
    (void)code;
    return py_none();
}

/* -------------------------------------------------------------------------
 * stdout / stderr — dummy write() instance
 * ------------------------------------------------------------------------- */

typedef struct {
    PyObject ob;
    /* empty — attributes managed via PyInstance attrs dict */
} PySysStream;

/* sys.stdout.write(data) — void return */
PyObject *py_sys_stream_write(PyObject *self, PyObject *args, uint16_t nargs) {
    (void)self;
    (void)nargs;
    /* Just ignore for now — real output bridges through syscall #1 */
    if (args && nargs >= 1 && py_kind(args) == PY_STR) {
        /* data available in ((PyStr*)args)->data, len */
    }
    return py_none();
}

PyObject *py_sys_stdout(void) {
    if (!sys_stdout_obj) {
        /* Create an instance with {"write": builtin} */
        PyObject *cls = py_class_new(
            (PyStr *)py_str_new((const uint8_t *)"stdout", 6), NULL);
        PyObject *inst = py_instance_new((PyClass *)cls);

        /* Attach a minimal "write" builtin via attrs */
        PyStr *name = (PyStr *)py_str_new((const uint8_t *)"write", 5);
        PyObject *fn = py_builtin_new(name, 0);  /* fn pointer set later by VM */
        py_set_attr(inst, name, fn);
        sys_stdout_obj = inst;
    }
    return sys_stdout_obj;
}

PyObject *py_sys_stderr(void) {
    if (!sys_stderr_obj) {
        PyObject *cls = py_class_new(
            (PyStr *)py_str_new((const uint8_t *)"stderr", 6), NULL);
        PyObject *inst = py_instance_new((PyClass *)cls);
        PyStr *name = (PyStr *)py_str_new((const uint8_t *)"write", 5);
        PyObject *fn = py_builtin_new(name, 0);
        py_set_attr(inst, name, fn);
        sys_stderr_obj = inst;
    }
    return sys_stderr_obj;
}

/* -------------------------------------------------------------------------
 * Module function/property table
 * ------------------------------------------------------------------------- */

typedef enum {
    PY_SYS_PROP = 0,   /* lazy getter for singleton */
    PY_SYS_EXIT = 1,   /* function taking one arg */
} PySysEntryKind;

typedef struct {
    const char *name;
    PySysEntryKind kind;
    PyObject *(*prop_fn)(void);     /* for PROP */
    PyObject *(*exit_fn)(PyObject *); /* for EXIT */
} PySysEntry;

static PySysEntry py_sys_table[] = {
    {"version",   PY_SYS_PROP, py_sys_version, 0},
    {"platform",  PY_SYS_PROP, py_sys_platform, 0},
    {"argv",      PY_SYS_PROP, py_sys_argv, 0},
    {"path",      PY_SYS_PROP, py_sys_path, 0},
    {"modules",   PY_SYS_PROP, py_sys_modules, 0},
    {"stdout",    PY_SYS_PROP, py_sys_stdout, 0},
    {"stderr",    PY_SYS_PROP, py_sys_stderr, 0},
    {"exit",      PY_SYS_EXIT, 0, py_sys_exit},
};

static const uint16_t py_sys_table_len =
    sizeof(py_sys_table) / sizeof(py_sys_table[0]);

const PySysEntry *py_sys_get_table(uint16_t *out_len) {
    if (out_len) *out_len = py_sys_table_len;
    return py_sys_table;
}

/* Force-reset all lazy singletons — called by VM at arena reset */
void py_sys_reset(void) {
    sys_version_obj  = 0;
    sys_platform_obj = 0;
    sys_argv_obj     = 0;
    sys_path_obj     = 0;
    sys_modules_obj  = 0;
    sys_stdout_obj   = 0;
    sys_stderr_obj   = 0;
}
