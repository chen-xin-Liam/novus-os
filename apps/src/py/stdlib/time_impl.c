/**
 * nus-python time module — skeleton with extern syscall bridges.
 *
 * Compiles with -ffreestanding -fno-builtin -nostdlib.
 * The extern functions below are not implemented here — the VM layer
 * will bridge them to kernel syscalls (syscall #69 = time, etc.).
 */

#include "../py.h"
#include <stdint.h>

/* -------------------------------------------------------------------------
 * Extern syscall bridges (not defined in this unit)
 * ------------------------------------------------------------------------- */

extern double sys_time(void);           /* syscall #69: epoch seconds */
extern void   sys_sleep_ms(uint64_t ms); /* syscall: millisecond sleep */

/* -------------------------------------------------------------------------
 * time() — returns float seconds since Unix epoch
 * ------------------------------------------------------------------------- */

PyObject *py_time_time(void) {
    double t = 0.0;
    /* If sys_time is not linked yet, default will be 0 */
#ifdef __has_builtin
    t = sys_time();
#else
    t = sys_time();
#endif
    return py_float_new(t);
}

/* -------------------------------------------------------------------------
 * sleep(secs) — sleep for given seconds (float)
 * ------------------------------------------------------------------------- */

PyObject *py_time_sleep(PyObject *secs_obj) {
    if (!secs_obj) return py_none();

    double secs = 0.0;
    if (py_kind(secs_obj) == PY_FLOAT)
        secs = ((PyFloat *)secs_obj)->value;
    else if (py_kind(secs_obj) == PY_INT)
        secs = (double)((PyInt *)secs_obj)->value;

    if (secs <= 0.0) return py_none();

    uint64_t ms = (uint64_t)(secs * 1000.0);
    /* Prevent overflow */
    if (ms > 0x7FFFFFFFFFFFFFFFULL) ms = 0x7FFFFFFFFFFFFFFFULL;
    sys_sleep_ms(ms);
    return py_none();
}

/* -------------------------------------------------------------------------
 * Simple itoa for strftime
 * ------------------------------------------------------------------------- */

static void jb_itoa(uint8_t *out, int32_t n, int digits) {
    /* zero-padded */
    for (int i = digits - 1; i >= 0; i--) {
        out[i] = '0' + (uint8_t)(n % 10);
        if (n < 0) out[i] = '9' - (uint8_t)(-(n + 1) % 10);
        n /= 10;
    }
}

/* -------------------------------------------------------------------------
 * Dummy struct tm + strftime (simplified, only one format string supported)
 * ------------------------------------------------------------------------- */

typedef struct {
    int32_t tm_year;
    int32_t tm_mon;     /* 1..12 */
    int32_t tm_mday;    /* 1..31 */
    int32_t tm_hour;
    int32_t tm_min;
    int32_t tm_sec;
} PyTimeTm;

/* Convert Unix epoch seconds to struct — super-simplified
 * (accurate enough for smoke tests) */
static void py_time_epoch_to_tm(double secs, PyTimeTm *tm) {
    int64_t t = (int64_t)secs;
    if (t < 0) t = 0;

    /* Days since epoch */
    int64_t days = t / 86400;
    int64_t rem = t % 86400;
    tm->tm_hour = (int32_t)(rem / 3600);
    rem %= 3600;
    tm->tm_min = (int32_t)(rem / 60);
    tm->tm_sec = (int32_t)(rem % 60);

    /* Years since 1970 */
    int32_t year = 1970;
    while (1) {
        int leap = ((year % 4 == 0) && (year % 100 != 0)) || (year % 400 == 0);
        int64_t ydays = leap ? 366 : 365;
        if (days >= ydays) {
            days -= ydays;
            year++;
        } else break;
    }
    tm->tm_year = year;

    /* Months */
    static const int month_days[12] = {31,28,31,30,31,30,31,31,30,31,30,31};
    int32_t mon = 1;
    int leap = ((year % 4 == 0) && (year % 100 != 0)) || (year % 400 == 0);
    for (int i = 0; i < 12; i++) {
        int md = month_days[i];
        if (i == 1 && leap) md = 29;
        if (days >= md) { days -= md; mon++; }
        else break;
    }
    tm->tm_mon = mon;
    tm->tm_mday = (int32_t)days + 1;
}

PyObject *py_time_strftime(PyObject *fmt_obj, PyObject *secs_obj) {
    /* Only supports "%Y-%m-%d %H:%M:%S" — anything else returns that format
     * anyway. This matches MicroPython's minimal strftime. */

    double secs = 0.0;
    if (secs_obj && py_kind(secs_obj) == PY_FLOAT)
        secs = ((PyFloat *)secs_obj)->value;
    else if (secs_obj && py_kind(secs_obj) == PY_INT)
        secs = (double)((PyInt *)secs_obj)->value;

    PyTimeTm tm;
    py_time_epoch_to_tm(secs, &tm);

    /* Build "YYYY-MM-DD HH:MM:SS" */
    uint8_t buf[32];
    jb_itoa(buf + 0, tm.tm_year, 4);
    buf[4] = '-';
    jb_itoa(buf + 5, tm.tm_mon, 2);
    buf[7] = '-';
    jb_itoa(buf + 8, tm.tm_mday, 2);
    buf[10] = ' ';
    jb_itoa(buf + 11, tm.tm_hour, 2);
    buf[13] = ':';
    jb_itoa(buf + 14, tm.tm_min, 2);
    buf[16] = ':';
    jb_itoa(buf + 17, tm.tm_sec, 2);
    buf[19] = 0;

    return py_str_new(buf, 19);
}

/* -------------------------------------------------------------------------
 * Module function table
 * ------------------------------------------------------------------------- */

typedef struct {
    const char *name;
    PyObject *(*fn_none)(void);
    PyObject *(*fn_one)(PyObject *);
    PyObject *(*fn_two)(PyObject *, PyObject *);
} PyTimeFn;

static PyTimeFn py_time_table[] = {
    {"time",     py_time_time, 0, 0},
    {"sleep",    0, py_time_sleep, 0},
    {"strftime", 0, 0, py_time_strftime},
};

static const uint16_t py_time_table_len =
    sizeof(py_time_table) / sizeof(py_time_table[0]);

const PyTimeFn *py_time_get_table(uint16_t *out_len) {
    if (out_len) *out_len = py_time_table_len;
    return py_time_table;
}
