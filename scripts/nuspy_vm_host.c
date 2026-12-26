/* nus-python host runner: load one flat code blob and execute it on the real
 * C VM (arena.c + obj.c + gc.c + vm.c compiled for the host).
 *
 * Usage: nuspy_vm_host <file.npy>
 *   exit 0  -> VM returned 0
 *   exit 1  -> load/exec failure (message on stderr)
 *
 * print() is captured by overriding the weak py_out_write hook, so the
 * program's stdout is exactly what bi_print emitted.
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#ifdef _WIN32
#include <io.h>
#include <fcntl.h>
#endif

#include "py.h"

static uint8_t g_buf[65536];

int64_t py_out_write(const uint8_t *buf, uint64_t len) {
    if (buf && len) fwrite(buf, 1, (size_t)len, stdout);
    return (int64_t)len;
}

/* Name of the class of an exception object (or of a class raised bare). */
static void exc_class_name(PyObject *e, const char **out, uint32_t *len) {
    *out = "?"; *len = 1;
    if (!e) return;
    PyClass *c = 0;
    if (e->kind == PY_EXCEPTION) c = ((PyException *)e)->cls;
    else if (e->kind == PY_CLASS) c = (PyClass *)e;
    if (c && c->name && c->name->len) {
        *out = (const char *)c->name->data;
        *len = c->name->len;
    }
}

/* A script that dies used to print nothing but "vm rc=-1", which made every
 * uncaught-exception test look the same. Say which class escaped, and the
 * message when it carries one. */
static void report_exception(void) {
    PyObject *e = py_vm_get_last_exception();
    if (!e) { fprintf(stderr, "no exception recorded\n"); return; }
    const char *nm; uint32_t nl;
    exc_class_name(e, &nm, &nl);
    fprintf(stderr, "uncaught %.*s", (int)nl, nm);
    if (e->kind == PY_EXCEPTION) {
        PyObject *args = ((PyException *)e)->args;
        if (args && args->kind == PY_TUPLE && ((PyTuple *)args)->len >= 1) {
            PyObject *first = ((PyTuple *)args)->items[0];
            if (first && first->kind == PY_STR && ((PyStr *)first)->len) {
                PyStr *s = (PyStr *)first;
                fprintf(stderr, ": %.*s", (int)s->len, (const char *)s->data);
            }
        }
    }
    fprintf(stderr, "\n");
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s <file.npy>\n", argv[0]);
        return 2;
    }
    /* Program output is byte-exact: without this the CRT rewrites every '\n'
     * into "\r\n" and every expectation file mismatches on Windows only. */
#ifdef _WIN32
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    FILE *f = fopen(argv[1], "rb");
    if (!f) {
        fprintf(stderr, "cannot open %s\n", argv[1]);
        return 2;
    }
    size_t n = fread(g_buf, 1, sizeof(g_buf), f);
    fclose(f);
    if (n < 12) {
        fprintf(stderr, "blob too short: %zu bytes\n", n);
        return 1;
    }

    py_vm_init();
    int32_t rc = py_vm_exec_blob(g_buf, (uint32_t)n, 0);
    fflush(stdout);
    if (rc != 0) {
        fprintf(stderr, "vm rc=%d\n", (int)rc);
        if (rc == -1) report_exception();
        return 1;
    }
    return 0;
}
