/**
 * nus-python json module — recursive-descent parser + dumper.
 *
 * Compiles with -ffreestanding -fno-builtin -nostdlib.
 * Uses arena allocator for all output strings.
 *
 * Simplifications (intentionally):
 *   - No string escape handling. Only accepts [A-Za-z0-9_ .-] inside strings.
 *   - Depth limit = 100.
 *   - Numbers: integers and floats (optional decimal point, optional sign).
 */

#include "../py.h"
#include <stdint.h>

/* -------------------------------------------------------------------------
 * Minimal local helpers (nostdlib — no strtol, no snprintf)
 * ------------------------------------------------------------------------- */

static int is_digit(uint8_t c) { return c >= '0' && c <= '9'; }
static int is_space(uint8_t c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }
static int is_alpha(uint8_t c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); }

/* -------------------------------------------------------------------------
 * dumps — serialize PyObject to JSON bytes appended to buf.
 * buf is a growable byte array in arena; we track length manually.
 * ------------------------------------------------------------------------- */

typedef struct {
    uint8_t *data;     /* points into arena */
    uint32_t len;
    uint32_t cap;
} JsonBuf;

static void jb_init(JsonBuf *jb) {
    jb->cap = 256;
    jb->data = (uint8_t *)py_arena_alloc(jb->cap, 8);
    jb->len = 0;
}

static void jb_put(JsonBuf *jb, uint8_t c) {
    if (jb->len >= jb->cap) {
        /* Grow in arena — allocate new buffer, copy old bytes */
        uint32_t new_cap = jb->cap * 2;
        uint8_t *new_buf = (uint8_t *)py_arena_alloc(new_cap, 8);
        for (uint32_t i = 0; i < jb->len; i++) new_buf[i] = jb->data[i];
        jb->data = new_buf;
        jb->cap = new_cap;
    }
    jb->data[jb->len++] = c;
}

static void jb_puts(JsonBuf *jb, const char *s) {
    while (*s) jb_put(jb, (uint8_t)*s++);
}

static void jb_putn(JsonBuf *jb, int64_t n) {
    char tmp[32];
    int i = 0;
    int neg = 0;
    if (n < 0) { neg = 1; n = -n; }
    if (n == 0) tmp[i++] = '0';
    while (n) { tmp[i++] = '0' + (int)(n % 10); n /= 10; }
    if (neg) tmp[i++] = '-';
    /* reverse */
    int a = 0, b = i - 1;
    while (a < b) { char t = tmp[a]; tmp[a] = tmp[b]; tmp[b] = t; a++; b--; }
    for (int j = 0; j < i; j++) jb_put(jb, (uint8_t)tmp[j]);
}

/* Very simple float → string: prints as integer if value is whole,
 * otherwise uses fixed-point. No scientific notation. */
static void jb_putf(JsonBuf *jb, double d) {
    if (d == 0.0) { jb_puts(jb, "0.0"); return; }

    int neg = 0;
    if (d < 0.0) { neg = 1; d = -d; }

    /* Integer part */
    int64_t ipart = (int64_t)d;
    double fp = d - (double)ipart;

    /* 6 decimal digits */
    int64_t fpart = (int64_t)(fp * 1000000.0 + 0.5);
    if (fpart == 1000000) { ipart++; fpart = 0; }

    if (neg) jb_put(jb, '-');
    jb_putn(jb, ipart);
    jb_put(jb, '.');
    /* print fpart with leading zeros */
    int64_t div = 100000;
    for (int k = 0; k < 6; k++) {
        jb_put(jb, (uint8_t)('0' + (fpart / div) % 10));
        div /= 10;
    }
}

/* Forward decl */
static void py_json_dumps_obj(JsonBuf *jb, PyObject *o, int depth);

static void py_json_dumps_obj(JsonBuf *jb, PyObject *o, int depth) {
    if (depth > 100) { jb_puts(jb, "\"<max depth>\""); return; }

    if (o == PY_NONE_OBJ) { jb_puts(jb, "null"); return; }
    if (o == PY_TRUE_OBJ) { jb_puts(jb, "true"); return; }
    if (o == PY_FALSE_OBJ) { jb_puts(jb, "false"); return; }

    switch (py_kind(o)) {
        case PY_INT: {
            PyInt *pi = (PyInt *)o;
            jb_putn(jb, pi->value);
            break;
        }
        case PY_FLOAT: {
            PyFloat *pf = (PyFloat *)o;
            jb_putf(jb, pf->value);
            break;
        }
        case PY_STR: {
            PyStr *ps = (PyStr *)o;
            jb_put(jb, '"');
            for (uint16_t i = 0; i < ps->len; i++)
                jb_put(jb, ps->data[i]);
            jb_put(jb, '"');
            break;
        }
        case PY_LIST: case PY_TUPLE: {
            PyList *pl = (PyList *)o;
            jb_put(jb, '[');
            for (uint16_t i = 0; i < pl->len; i++) {
                if (i > 0) jb_put(jb, ',');
                py_json_dumps_obj(jb, pl->items[i], depth + 1);
            }
            jb_put(jb, ']');
            break;
        }
        case PY_DICT: {
            PyDict *pd = (PyDict *)o;
            jb_put(jb, '{');
            /* Insertion order, like CPython's json.dumps. */
            int first = 1;
            for (uint16_t i = 0; i < pd->len; i++) {
                PyObject *key = py_dict_key_at(pd, i);
                if (!PY_DICT_KEY_LIVE(key)) continue;
                PyObject *val = py_dict_get(pd, key);
                if (!first) jb_put(jb, ',');
                first = 0;
                py_json_dumps_obj(jb, key, depth + 1);
                jb_put(jb, ':');
                py_json_dumps_obj(jb, val, depth + 1);
            }
            jb_put(jb, '}');
            break;
        }
        default:
            jb_puts(jb, "null");  /* unknown type → null */
            break;
    }
}

/* Public dumps: takes a pre-allocated PyStr, writes serialized JSON
 * into its data region (grows arena backing via realloc).
 *
 * Actually we can't resize PyStr inline — instead we return a fresh PyStr
 * allocated in arena. */
PyObject *py_json_dumps(PyObject *o) {
    JsonBuf jb;
    jb_init(&jb);
    py_json_dumps_obj(&jb, o, 0);

    if (!jb.data) return py_str_new((const uint8_t *)"", 0);
    return py_str_new(jb.data, (uint16_t)jb.len);
}

/* -------------------------------------------------------------------------
 * loads — recursive descent parser
 * ------------------------------------------------------------------------- */

typedef struct {
    const uint8_t *buf;
    uint16_t len;
    uint16_t pos;
    int depth;
    int error;  /* non-zero on error */
} JsonLexer;

static void jlx_skip_ws(JsonLexer *lx) {
    while (lx->pos < lx->len && is_space(lx->buf[lx->pos])) lx->pos++;
}

static uint8_t jlx_peek(JsonLexer *lx) {
    if (lx->pos >= lx->len) { lx->error = 1; return 0; }
    return lx->buf[lx->pos];
}

static uint8_t jlx_next(JsonLexer *lx) {
    if (lx->pos >= lx->len) { lx->error = 1; return 0; }
    return lx->buf[lx->pos++];
}

static int jlx_expect(JsonLexer *lx, uint8_t c) {
    jlx_skip_ws(lx);
    if (jlx_peek(lx) != c) { lx->error = 1; return 0; }
    lx->pos++;
    return 1;
}

/* Forward decl */
static PyObject *jlx_parse_value(JsonLexer *lx);

static PyObject *jlx_parse_number(JsonLexer *lx) {
    uint16_t start = lx->pos;
    int is_float = 0;
    int neg = 0;

    if (jlx_peek(lx) == '-') { neg = 1; lx->pos++; }

    /* integer digits */
    if (jlx_peek(lx) == '0') {
        lx->pos++;
    } else {
        if (!is_digit(jlx_peek(lx))) { lx->error = 1; return py_int_new(0); }
        while (lx->pos < lx->len && is_digit(lx->buf[lx->pos])) lx->pos++;
    }

    /* decimal */
    if (lx->pos < lx->len && lx->buf[lx->pos] == '.') {
        is_float = 1;
        lx->pos++;
        while (lx->pos < lx->len && is_digit(lx->buf[lx->pos])) lx->pos++;
    }

    /* exponent (simplified: just digits after e/E) */
    if (lx->pos < lx->len && (lx->buf[lx->pos] == 'e' || lx->buf[lx->pos] == 'E')) {
        is_float = 1;
        lx->pos++;
        if (lx->pos < lx->len && (lx->buf[lx->pos] == '+' || lx->buf[lx->pos] == '-'))
            lx->pos++;
        while (lx->pos < lx->len && is_digit(lx->buf[lx->pos])) lx->pos++;
    }

    uint16_t len = lx->pos - start;
    const uint8_t *s = lx->buf + start;

    if (is_float) {
        /* parse as float — simple decimal */
        double val = 0.0;
        int dot = 0;
        int64_t frac = 0;
        int frac_digits = 0;
        int neg_sign = 0;
        int has_exp = 0;
        int exp_val = 0;
        int exp_neg = 0;

        uint16_t i = 0;
        if (s[i] == '-') { neg_sign = 1; i++; }

        while (i < len) {
            uint8_t c = s[i++];
            if (c == '.') { dot = 1; continue; }
            if (c == 'e' || c == 'E') { has_exp = 1; continue; }
            if (c == '+') continue;
            if (c == '-') { exp_neg = 1; continue; }
            if (!is_digit(c)) continue;
            if (has_exp) {
                exp_val = exp_val * 10 + (c - '0');
            } else if (dot) {
                frac = frac * 10 + (c - '0');
                frac_digits++;
            } else {
                val = val * 10.0 + (c - '0');
            }
        }

        double frac_div = 1.0;
        for (int k = 0; k < frac_digits; k++) frac_div *= 10.0;
        val += (double)frac / frac_div;

        if (neg_sign) val = -val;

        if (has_exp) {
            double emul = 1.0;
            for (int k = 0; k < exp_val; k++) emul *= 10.0;
            if (exp_neg) val /= emul; else val *= emul;
        }

        return py_float_new(val);
    } else {
        /* parse as int */
        int64_t val = 0;
        int sign = 1;
        uint16_t i = 0;
        if (s[0] == '-') { sign = -1; i = 1; }
        for (; i < len; i++) {
            if (!is_digit(s[i])) continue;
            val = val * 10 + (s[i] - '0');
        }
        return py_int_new(val * sign);
    }
}

static PyObject *jlx_parse_string(JsonLexer *lx) {
    /* skip opening quote */
    if (jlx_peek(lx) != '"') { lx->error = 1; return py_str_new((const uint8_t *)"", 0); }
    lx->pos++;

    uint16_t start = lx->pos;

    while (lx->pos < lx->len) {
        uint8_t c = lx->buf[lx->pos];
        if (c == '"') break;
        if (c == '\\') { lx->error = 1; return py_str_new((const uint8_t *)"", 0); }
        lx->pos++;
    }

    uint16_t str_len = lx->pos - start;
    /* skip closing quote */
    if (jlx_peek(lx) != '"') { lx->error = 1; return py_str_new((const uint8_t *)"", 0); }
    lx->pos++;

    return py_str_new(lx->buf + start, str_len);
}

static PyObject *jlx_parse_array(JsonLexer *lx) {
    /* skip opening bracket */
    lx->pos++;
    jlx_skip_ws(lx);

    PyObject *list = py_list_new();

    if (jlx_peek(lx) == ']') { lx->pos++; return list; }

    while (1) {
        jlx_skip_ws(lx);
        PyObject *item = jlx_parse_value(lx);
        if (lx->error) return list;
        py_list_append((PyList *)list, item);

        jlx_skip_ws(lx);
        if (jlx_peek(lx) == ',') { lx->pos++; continue; }
        if (jlx_peek(lx) == ']') { lx->pos++; break; }
        lx->error = 1; break;
    }
    return list;
}

static PyObject *jlx_parse_object(JsonLexer *lx) {
    /* skip opening brace */
    lx->pos++;
    jlx_skip_ws(lx);

    PyObject *dict = py_dict_new();

    if (jlx_peek(lx) == '}') { lx->pos++; return dict; }

    while (1) {
        jlx_skip_ws(lx);
        if (jlx_peek(lx) != '"') { lx->error = 1; return dict; }
        PyObject *key = jlx_parse_string(lx);
        if (lx->error) return dict;

        jlx_skip_ws(lx);
        if (jlx_peek(lx) != ':') { lx->error = 1; return dict; }
        lx->pos++;

        jlx_skip_ws(lx);
        PyObject *val = jlx_parse_value(lx);
        if (lx->error) return dict;

        py_dict_set((PyDict *)dict, key, val);

        jlx_skip_ws(lx);
        if (jlx_peek(lx) == ',') { lx->pos++; continue; }
        if (jlx_peek(lx) == '}') { lx->pos++; break; }
        lx->error = 1; break;
    }
    return dict;
}

static PyObject *jlx_parse_value(JsonLexer *lx) {
    lx->depth++;
    if (lx->depth > 100) { lx->error = 1; lx->depth--; return py_none(); }

    jlx_skip_ws(lx);

    uint8_t c = jlx_peek(lx);
    if (c == '"') return jlx_parse_string(lx);
    if (c == '[') return jlx_parse_array(lx);
    if (c == '{') return jlx_parse_object(lx);
    if (c == 't') {
        /* true */
        if (lx->pos + 4 <= lx->len &&
            lx->buf[lx->pos+0] == 't' &&
            lx->buf[lx->pos+1] == 'r' &&
            lx->buf[lx->pos+2] == 'u' &&
            lx->buf[lx->pos+3] == 'e') {
            lx->pos += 4;
            lx->depth--;
            return py_true();
        }
        lx->error = 1; lx->depth--; return py_none();
    }
    if (c == 'f') {
        if (lx->pos + 5 <= lx->len &&
            lx->buf[lx->pos+0] == 'f' &&
            lx->buf[lx->pos+1] == 'a' &&
            lx->buf[lx->pos+2] == 'l' &&
            lx->buf[lx->pos+3] == 's' &&
            lx->buf[lx->pos+4] == 'e') {
            lx->pos += 5;
            lx->depth--;
            return py_false();
        }
        lx->error = 1; lx->depth--; return py_none();
    }
    if (c == 'n') {
        if (lx->pos + 4 <= lx->len &&
            lx->buf[lx->pos+0] == 'n' &&
            lx->buf[lx->pos+1] == 'u' &&
            lx->buf[lx->pos+2] == 'l' &&
            lx->buf[lx->pos+3] == 'l') {
            lx->pos += 4;
            lx->depth--;
            return py_none();
        }
        lx->error = 1; lx->depth--; return py_none();
    }
    if (is_digit(c) || c == '-') { lx->depth--; return jlx_parse_number(lx); }

    lx->error = 1; lx->depth--; return py_none();
}

PyObject *py_json_loads(const uint8_t *buf, uint16_t len) {
    JsonLexer lx;
    lx.buf = buf;
    lx.len = len;
    lx.pos = 0;
    lx.depth = 0;
    lx.error = 0;

    PyObject *result = jlx_parse_value(&lx);
    if (lx.error) return py_none();
    return result;
}

/* -------------------------------------------------------------------------
 * Module function table
 * ------------------------------------------------------------------------- */

typedef struct {
    const char *name;
    PyObject *(*dumps_fn)(PyObject *);
    PyObject *(*loads_fn)(const uint8_t *, uint16_t);
} PyJsonFn;

static PyJsonFn py_json_table[] = {
    {"dumps", py_json_dumps, 0},
    {"loads", 0, py_json_loads},
};

static const uint16_t py_json_table_len =
    sizeof(py_json_table) / sizeof(py_json_table[0]);

const PyJsonFn *py_json_get_table(uint16_t *out_len) {
    if (out_len) *out_len = py_json_table_len;
    return py_json_table;
}
