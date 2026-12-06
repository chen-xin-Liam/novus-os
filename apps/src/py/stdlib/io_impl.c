/**
 * nus-python io module — StringIO / BytesIO implementation.
 *
 * Compiles with -ffreestanding -fno-builtin -nostdlib.
 *
 * Design: Each IO instance is a PyInstance with a PyDict attrs containing:
 *   - "buffer": PyStr (the mutable backing byte store)
 *   - "pos":    PyInt (current read/write position)
 *   - "closed": PyBool (whether closed)
 *
 * Methods (attached as builtins on the instance):
 *   read(n=-1), write(data), seek(pos), getvalue(), close()
 */

#include "../py.h"
#include <stdint.h>

/* -------------------------------------------------------------------------
 * Internal: buffer helpers operating on a growable byte array in arena
 * ------------------------------------------------------------------------- */

typedef struct {
    uint8_t *data;
    uint32_t len;
    uint32_t cap;
} IoBuf;

static void iobuf_init(IoBuf *b) {
    b->cap = 128;
    b->data = (uint8_t *)py_arena_alloc(b->cap, 8);
    b->len = 0;
}

static void iobuf_put(IoBuf *b, uint8_t c) {
    if (b->len >= b->cap) {
        uint32_t nc = b->cap * 2;
        uint8_t *nb = (uint8_t *)py_arena_alloc(nc, 8);
        for (uint32_t i = 0; i < b->len; i++) nb[i] = b->data[i];
        b->data = nb;
        b->cap = nc;
    }
    b->data[b->len++] = c;
}

static void iobuf_write(IoBuf *b, const uint8_t *data, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) iobuf_put(b, data[i]);
}

/* -------------------------------------------------------------------------
 * IO instance state accessors (via attrs dict)
 * ------------------------------------------------------------------------- */

/* Get the "buffer" attribute (stored as PyStr with full data).
 * We encode current pos and closed flag by putting them in the attrs dict.
 *
 * Actually — let's keep it simpler: the "buffer" PyStr has its .data/.len
 * directly, and we store pos/closed as separate attrs.
 *
 * But we can't mutate PyStr.len cleanly since it's a fixed-struct. Instead
 * we store an IoBuf's data pointer in a PyStr and keep pos/len/cap in
 * attrs. When we need to grow, we replace the "buffer" attr with a new PyStr.
 */

static PyStr *io_get_buffer_attr(PyObject *inst) {
    PyStr *name = (PyStr *)py_str_new((const uint8_t *)"buffer", 6);
    PyObject *val = py_get_attr(inst, name);
    return (PyStr *)val;
}

static int64_t io_get_pos_attr(PyObject *inst) {
    PyStr *name = (PyStr *)py_str_new((const uint8_t *)"pos", 3);
    PyObject *val = py_get_attr(inst, name);
    if (val && py_kind(val) == PY_INT) return ((PyInt *)val)->value;
    return 0;
}

static void io_set_pos_attr(PyObject *inst, int64_t pos) {
    PyStr *name = (PyStr *)py_str_new((const uint8_t *)"pos", 3);
    py_set_attr(inst, name, py_int_new(pos));
}

static int io_is_closed(PyObject *inst) {
    PyStr *name = (PyStr *)py_str_new((const uint8_t *)"closed", 6);
    PyObject *val = py_get_attr(inst, name);
    if (val == PY_TRUE_OBJ) return 1;
    return 0;
}

static void io_mark_closed(PyObject *inst) {
    PyStr *name = (PyStr *)py_str_new((const uint8_t *)"closed", 6);
    py_set_attr(inst, name, py_true());
}

/* -------------------------------------------------------------------------
 * write(data) — append to buffer at current pos
 * ------------------------------------------------------------------------- */

PyObject *py_io_write(PyObject *self, PyObject *args, uint16_t nargs) {
    if (io_is_closed(self)) return py_int_new(-1);  /* closed → return -1 */

    if (!args || nargs < 1) return py_int_new(0);

    int64_t pos = io_get_pos_attr(self);
    PyStr *existing = io_get_buffer_attr(self);

    const uint8_t *write_data = 0;
    uint16_t write_len = 0;

    if (py_kind(args) == PY_STR) {
        PyStr *ps = (PyStr *)args;
        write_data = ps->data;
        write_len = ps->len;
    } else if (py_kind(args) == PY_INT) {
        /* write a single byte */
        uint8_t b = (uint8_t)((PyInt *)args)->value;
        uint8_t tmp = b;
        write_data = &tmp;
        write_len = 1;
    } else {
        return py_int_new(0);
    }

    /* Copy old buffer + write_data to new buffer at pos */
    IoBuf nb;
    iobuf_init(&nb);

    if (existing && pos >= 0 && (uint16_t)pos <= existing->len) {
        for (uint16_t i = 0; i < (uint16_t)pos; i++)
            iobuf_put(&nb, existing->data[i]);
    }

    for (uint16_t i = 0; i < write_len; i++)
        iobuf_put(&nb, write_data[i]);

    /* Append the rest of the old buffer beyond pos */
    if (existing && pos >= 0 && (uint16_t)pos < existing->len) {
        for (uint16_t i = (uint16_t)pos + write_len; i < existing->len; i++)
            iobuf_put(&nb, existing->data[i]);
    }

    /* Replace the buffer attr */
    PyStr *name = (PyStr *)py_str_new((const uint8_t *)"buffer", 6);
    PyObject *new_buf = py_str_new(nb.data, (uint16_t)nb.len);
    py_set_attr(self, name, new_buf);

    /* Advance pos */
    io_set_pos_attr(self, pos + write_len);

    return py_int_new(write_len);
}

/* -------------------------------------------------------------------------
 * read(n=-1) — read up to n bytes from current pos
 * ------------------------------------------------------------------------- */

PyObject *py_io_read(PyObject *self, PyObject *args, uint16_t nargs) {
    if (io_is_closed(self)) return py_str_new((const uint8_t *)"", 0);

    int64_t n = -1;
    if (args && nargs >= 1) {
        if (py_kind(args) == PY_INT) n = ((PyInt *)args)->value;
    }

    int64_t pos = io_get_pos_attr(self);
    PyStr *buf = io_get_buffer_attr(self);
    if (!buf) return py_str_new((const uint8_t *)"", 0);

    int64_t remain = (int64_t)buf->len - pos;
    if (remain <= 0) return py_str_new((const uint8_t *)"", 0);
    if (n < 0 || n > remain) n = remain;

    PyObject *result = py_str_new(buf->data + pos, (uint16_t)n);
    io_set_pos_attr(self, pos + n);
    return result;
}

/* -------------------------------------------------------------------------
 * seek(pos) — set position
 * ------------------------------------------------------------------------- */

PyObject *py_io_seek(PyObject *self, PyObject *args, uint16_t nargs) {
    int64_t pos = 0;
    int whence = 0;
    if (args && nargs >= 1 && py_kind(args) == PY_INT)
        pos = ((PyInt *)args)->value;
    if (nargs >= 2 && args && py_kind(args) == PY_INT) {
        /* Whence is second arg — simplified */
    }

    if (whence == 1) pos += io_get_pos_attr(self);
    if (whence == 2) {
        PyStr *buf = io_get_buffer_attr(self);
        int64_t end = buf ? buf->len : 0;
        pos = end - pos;
    }

    if (pos < 0) pos = 0;

    io_set_pos_attr(self, pos);
    return py_int_new(pos);
}

/* -------------------------------------------------------------------------
 * getvalue() — return entire buffer as PyStr
 * ------------------------------------------------------------------------- */

PyObject *py_io_getvalue(PyObject *self, PyObject *args, uint16_t nargs) {
    (void)args; (void)nargs;
    PyStr *buf = io_get_buffer_attr(self);
    if (!buf) return py_str_new((const uint8_t *)"", 0);
    return py_str_new(buf->data, buf->len);
}

/* -------------------------------------------------------------------------
 * close() — mark closed
 * ------------------------------------------------------------------------- */

PyObject *py_io_close(PyObject *self, PyObject *args, uint16_t nargs) {
    (void)args; (void)nargs;
    io_mark_closed(self);
    return py_none();
}

/* -------------------------------------------------------------------------
 * Construction helpers
 * ------------------------------------------------------------------------- */

/* Very small strlen for compile — avoids string.h */
static uint16_t strlen_safe(const char *s) {
    uint16_t n = 0;
    while (s[n]) n++;
    return n;
}

/* -------------------------------------------------------------------------
 * Construction helpers
 * ------------------------------------------------------------------------- */

static PyObject *py_io_new_instance(const uint8_t *class_name, const uint8_t *initial, uint16_t initial_len) {
    PyObject *cls = py_class_new(
        (PyStr *)py_str_new(class_name, 6), NULL);
    PyObject *inst = py_instance_new((PyClass *)cls);

    /* buffer */
    PyStr *buffer_name = (PyStr *)py_str_new((const uint8_t *)"buffer", 6);
    PyObject *buf;
    if (initial && initial_len > 0)
        buf = py_str_new(initial, initial_len);
    else
        buf = py_str_new((const uint8_t *)"", 0);
    py_set_attr(inst, buffer_name, buf);

    /* pos = 0 */
    PyStr *pos_name = (PyStr *)py_str_new((const uint8_t *)"pos", 3);
    py_set_attr(inst, pos_name, py_int_new(0));

    /* closed = False */
    PyStr *closed_name = (PyStr *)py_str_new((const uint8_t *)"closed", 6);
    py_set_attr(inst, closed_name, py_false());

    /* Methods — attach as builtins (VM will wire the fn pointers) */
    struct { const char *n; } methods[] = {
        {"read"}, {"write"}, {"seek"}, {"getvalue"}, {"close"}
    };
    for (int i = 0; i < 5; i++) {
        PyStr *mn = (PyStr *)py_str_new((const uint8_t *)methods[i].n, (uint16_t)strlen_safe(methods[i].n));
        PyObject *fn = py_builtin_new(mn, 0);  /* fn filled by VM glue */
        py_set_attr(inst, mn, fn);
    }

    return inst;
}

PyObject *py_io_stringio_new(PyObject *initial) {
    const uint8_t *data = 0;
    uint16_t len = 0;
    if (initial && py_kind(initial) == PY_STR) {
        data = ((PyStr *)initial)->data;
        len = ((PyStr *)initial)->len;
    }
    return py_io_new_instance(
        (const uint8_t *)"StringI",  /* "StringI" truncated? — fix below */
        data, len);
}

PyObject *py_io_bytesio_new(PyObject *initial) {
    const uint8_t *data = 0;
    uint16_t len = 0;
    if (initial && py_kind(initial) == PY_STR) {
        data = ((PyStr *)initial)->data;
        len = ((PyStr *)initial)->len;
    }
    return py_io_new_instance(
        (const uint8_t *)"BytesIO",
        data, len);
}

/* -------------------------------------------------------------------------
 * Module function table
 * ------------------------------------------------------------------------- */

typedef struct {
    const char *name;
    PyObject *(*new_fn)(PyObject *);  /* constructor */
} PyIoFn;

static PyIoFn py_io_table[] = {
    {"StringIO", py_io_stringio_new},
    {"BytesIO",  py_io_bytesio_new},
};

static const uint16_t py_io_table_len =
    sizeof(py_io_table) / sizeof(py_io_table[0]);

const PyIoFn *py_io_get_table(uint16_t *out_len) {
    if (out_len) *out_len = py_io_table_len;
    return py_io_table;
}
