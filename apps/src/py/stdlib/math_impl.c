/**
 * nus-python math module — freestanding C implementation (no libm).
 *
 * Uses -ffreestanding -fno-builtin -nostdlib.
 * All double precision math functions are implemented with Taylor series
 * and Newton iteration.
 */

#include "../py.h"
#include <stdint.h>

/* Forward declarations — functions defined later but used earlier */
int    py_math_isinf(double x);
int    py_math_isnan(double x);
double py_math_trunc(double x);

/* -------------------------------------------------------------------------
 * Constants
 * ------------------------------------------------------------------------- */

#define PY_MATH_PI  3.14159265358979323846
#define PY_MATH_E   2.71828182845904523536

/* -------------------------------------------------------------------------
 * IEEE 754 bit-level helpers
 * ------------------------------------------------------------------------- */

typedef union {
    double d;
    uint64_t u;
} py_math_bits_t;

static uint64_t py_math_d2u(double x) {
    py_math_bits_t b;
    b.d = x;
    return b.u;
}

static double py_math_u2d(uint64_t u) {
    py_math_bits_t b;
    b.u = u;
    return b.d;
}

static double py_math_fabs(double x) {
    py_math_bits_t b;
    b.d = x;
    b.u &= 0x7FFFFFFFFFFFFFFFULL;
    return b.d;
}

/* -------------------------------------------------------------------------
 * sqrt — Newton iteration + bit-trick initial guess
 * ------------------------------------------------------------------------- */

double py_math_sqrt(double x) {
    if (x < 0.0) return py_math_u2d(0x7FF8000000000001ULL); /* NaN */
    if (x == 0.0) return 0.0;
    if (py_math_isinf(x)) return x;

    py_math_bits_t b;
    b.d = x;

    /* Bit trick initial guess: treat as integer, halve exponent */
    uint64_t guess_bits = (b.u >> 1) + 0x1FF8000000000000ULL;
    double g = py_math_u2d(guess_bits);

    /* Newton iteration: g = (g + x/g) / 2 */
    for (int i = 0; i < 15; i++) {
        g = 0.5 * (g + x / g);
    }
    return g;
}

/* -------------------------------------------------------------------------
 * Range reduction helpers for trig
 * ------------------------------------------------------------------------- */

/* Reduce angle to [-PI/2, PI/2] using mod 2PI and quadrant flip.
 * Returns reduced value * sign: flip = 0 → sin/cos unchanged,
 * flip = 1 → sin(x) = +cos(r), cos(x) = -sin(r),
 * flip = 2 → sin(x) = -sin(r), cos(x) = -cos(r),
 * flip = 3 → sin(x) = -cos(r), cos(x) = +sin(r). */
static double py_math_reduce(double x, int *quadrant) {
    double pi2 = PY_MATH_PI * 2.0;

    /* Handle large values with repeated subtraction */
    double y = py_math_fabs(x);
    while (y >= pi2) y -= pi2;

    int q;
    if (y < PY_MATH_PI * 0.5) q = 0;
    else if (y < PY_MATH_PI) { q = 1; y -= PY_MATH_PI * 0.5; }
    else if (y < PY_MATH_PI * 1.5) { q = 2; y -= PY_MATH_PI; }
    else { q = 3; y -= PY_MATH_PI * 1.5; }

    *quadrant = q;
    return y;
}

/* -------------------------------------------------------------------------
 * Taylor series evaluator: sum_{n=0}^{N-1} coefs[n] * x^n
 * Uses Horner's method.
 * ------------------------------------------------------------------------- */

static double py_math_taylor(const double *coefs, int n, double x) {
    double s = 0.0;
    for (int i = n - 1; i >= 0; i--) {
        s = s * x + coefs[i];
    }
    return s;
}

/* -------------------------------------------------------------------------
 * sin/cos — Taylor 15th order after range reduction to [-PI/4, PI/4]
 * ------------------------------------------------------------------------- */

double py_math_sin(double x) {
    if (py_math_isnan(x) || py_math_isinf(x))
        return py_math_u2d(0x7FF8000000000001ULL); /* NaN */

    int q;
    double r = py_math_reduce(x, &q);
    int sign = (x < 0.0) ? -1 : 1;

    /* Taylor for sin on [-PI/4, PI/4] (15th order = 8 terms, odd only) */
    double sin_coefs[] = {
        0.0,
        1.0,
        0.0,
        -1.0 / 6.0,
        0.0,
         1.0 / 120.0,
        0.0,
        -1.0 / 5040.0,
        0.0,
         1.0 / 362880.0,
        0.0,
        -1.0 / 39916800.0,
        0.0,
         1.0 / 6227020800.0,  /* 13! */
    };
    double val = py_math_taylor(sin_coefs, 13, r);

    switch (q) {
        case 0: return sign * val;
        case 1: return sign * py_math_taylor(
            (double[]){1.0, 0.0, -0.5, 0.0, 1.0/24.0, 0.0, -1.0/720.0, 0.0, 1.0/40320.0}, 9, r);
        case 2: return sign * (-val);
        case 3: return sign * (-py_math_taylor(
            (double[]){1.0, 0.0, -0.5, 0.0, 1.0/24.0, 0.0, -1.0/720.0, 0.0, 1.0/40320.0}, 9, r));
    }
    return 0.0;
}

double py_math_cos(double x) {
    if (py_math_isnan(x) || py_math_isinf(x))
        return py_math_u2d(0x7FF8000000000001ULL);

    int q;
    double r = py_math_reduce(x, &q);

    /* Taylor for cos (15th order = 8 terms, even only) */
    double cos_coefs[] = {
        1.0,
        0.0,
        -0.5,
        0.0,
         1.0 / 24.0,
        0.0,
        -1.0 / 720.0,
        0.0,
         1.0 / 40320.0,
        0.0,
        -1.0 / 3628800.0,
        0.0,
         1.0 / 479001600.0,
        0.0,
        -1.0 / 87178291200.0,  /* 14! */
    };
    double val = py_math_taylor(cos_coefs, 15, r);

    switch (q) {
        case 0: return val;
        case 1: return -py_math_sin(r);
        case 2: return -val;
        case 3: return py_math_sin(r);
    }
    return 0.0;
}

double py_math_tan(double x) {
    double s = py_math_sin(x);
    double c = py_math_cos(x);
    if (py_math_fabs(c) < 1e-15)
        return py_math_u2d(0x7FF0000000000000ULL); /* Inf */
    return s / c;
}

/* -------------------------------------------------------------------------
 * exp — 2^k reduction + Taylor 20th order on reduced r
 * ------------------------------------------------------------------------- */

double py_math_exp(double x) {
    /* Special cases */
    if (py_math_isnan(x)) return x;
    if (x > 709.0) return py_math_u2d(0x7FF0000000000000ULL); /* +Inf */
    if (x < -745.0) return 0.0;

    /* Decompose x = k * ln2 + r, where |r| <= ln2/2 */
    double kd = x / 0.69314718055994530942;  /* x / ln2 */
    int32_t k = (int32_t)(kd + (kd >= 0.0 ? 0.5 : -0.5));  /* round to nearest */
    double r = x - (double)k * 0.69314718055994530942;

    /* Taylor series for exp(r) around 0, 20 terms */
    double exp_coefs[] = {
        1.0,
        1.0,
        1.0 / 2.0,
        1.0 / 6.0,
        1.0 / 24.0,
        1.0 / 120.0,
        1.0 / 720.0,
        1.0 / 5040.0,
        1.0 / 40320.0,
        1.0 / 362880.0,
        1.0 / 3628800.0,
        1.0 / 39916800.0,
        1.0 / 479001600.0,
        1.0 / 6227020800.0,
        1.0 / 87178291200.0,
        1.0 / 1307674368000.0,
        1.0 / 20922789888000.0,
        1.0 / 355687428096000.0,
        1.0 / 6402373705728000.0,
        1.0 / 121645100408832000.0,
    };
    double er = py_math_taylor(exp_coefs, 20, r);

    /* result = er * 2^k — multiply by shifting exponent */
    py_math_bits_t scale;
    if (k > 0) {
        scale.u = (uint64_t)(k & 0x7FF) << 52;  /* 2^k as a double bit pattern */
        if (k > 1023) return py_math_u2d(0x7FF0000000000000ULL);
    } else {
        scale.u = (uint64_t)(0x7FF + k) << 52;
    }
    return er * scale.d;
}

/* -------------------------------------------------------------------------
 * log — k*ln2 + ln(m), Newton iteration for e^y = m
 * ------------------------------------------------------------------------- */

double py_math_log(double x) {
    if (py_math_isnan(x)) return x;
    if (x < 0.0) return py_math_u2d(0x7FF8000000000001ULL); /* NaN */
    if (x == 0.0) return py_math_u2d(0xFFF0000000000000ULL); /* -Inf */
    if (py_math_isinf(x)) return x;

    /* Decompose x = m * 2^k, where 1 <= m < 2 */
    py_math_bits_t b;
    b.d = x;
    int32_t exponent = (int32_t)((b.u >> 52) & 0x7FF) - 1023;
    uint64_t mantissa_bits = (b.u & 0x000FFFFFFFFFFFFFULL) | 0x3FF0000000000000ULL;
    double m = py_math_u2d(mantissa_bits);
    double k = (double)exponent;

    /* Newton solve: find y such that exp(y) = m */
    double y = (m - 1.0) * 2.0 / (m + 1.0);  /* initial guess */
    for (int i = 0; i < 30; i++) {
        double ey = py_math_exp(y);
        double dy = (ey - m) / ey;
        y -= dy;
        if (py_math_fabs(dy) < 1e-15) break;
    }

    return k * 0.69314718055994530942 + y;
}

double py_math_log2(double x) {
    return py_math_log(x) / 0.69314718055994530942;
}

double py_math_log10(double x) {
    return py_math_log(x) / 2.30258509299404568402;
}

double py_math_pow(double x, double y) {
    /* 0^0 = 1, x^0 = 1 */
    if (y == 0.0) return 1.0;
    if (py_math_isnan(x) || py_math_isnan(y))
        return py_math_u2d(0x7FF8000000000001ULL);
    if (x == 0.0) {
        if (y > 0.0) return 0.0;
        return py_math_u2d(0x7FF8000000000001ULL);
    }
    if (x < 0.0) {
        /* Negative base: check if y is integer */
        double yi;
        /* truncate */
        if (py_math_fabs(y - (yi = py_math_trunc(y))) < 1e-12) {
            /* y is integer — compute sign */
            if ((int64_t)yi % 2 == 0)
                return py_math_exp(yi * py_math_log(py_math_fabs(x)));
            else
                return -py_math_exp(yi * py_math_log(py_math_fabs(x)));
        }
        return py_math_u2d(0x7FF8000000000001ULL); /* NaN for non-integer y */
    }
    return py_math_exp(y * py_math_log(x));
}

/* -------------------------------------------------------------------------
 * abs, floor, ceil, trunc — simple helpers
 * ------------------------------------------------------------------------- */

double py_math_abs(double x) {
    py_math_bits_t b;
    b.d = x;
    b.u &= 0x7FFFFFFFFFFFFFFFULL;
    return b.d;
}

double py_math_floor(double x) {
    /* Truncate toward -inf */
    py_math_bits_t b;
    b.d = x;
    uint64_t sign = b.u & 0x8000000000000000ULL;

    /* Small values: ±0, ±<1 */
    int32_t exp = (int32_t)((b.u >> 52) & 0x7FF) - 1023;
    if (exp < 0) {
        /* |x| < 1 */
        if (sign && b.d != 0.0) return -1.0;
        return 0.0;
    }
    if (exp >= 52) return x;  /* already integer */

    /* Mask off fractional bits */
    uint64_t frac_mask = (1ULL << (52 - exp)) - 1;
    b.u &= ~frac_mask;
    /* If negative and had fractional part, subtract 1 */
    if (sign && (b.d != x)) {
        b.u -= 1ULL << (52 - exp);
    }
    return b.d;
}

double py_math_ceil(double x) {
    return -py_math_floor(-x);
}

double py_math_trunc(double x) {
    if (x >= 0.0) return py_math_floor(x);
    return py_math_ceil(x);
}

double py_math_degrees(double x) {
    return x * (180.0 / PY_MATH_PI);
}

double py_math_radians(double x) {
    return x * (PY_MATH_PI / 180.0);
}

/* -------------------------------------------------------------------------
 * isinf / isnan — IEEE 754
 * ------------------------------------------------------------------------- */

int py_math_isinf(double x) {
    uint64_t u = py_math_d2u(x);
    return (u & 0x7FFFFFFFFFFFFFFFULL) == 0x7FF0000000000000ULL;
}

int py_math_isnan(double x) {
    uint64_t u = py_math_d2u(x);
    return (u & 0x7FF0000000000000ULL) == 0x7FF0000000000000ULL &&
           (u & 0x000FFFFFFFFFFFFFULL) != 0ULL;
}

/* -------------------------------------------------------------------------
 * Function table for VM registration
 * ------------------------------------------------------------------------- */

typedef struct {
    const char *name;
    double (*fn)(double);
} PyMathFn;

/* 2-argument pow uses py_math_pow, but we keep 1-arg table and
 * the VM handles the special case by checking name==="pow" */

static PyMathFn py_math_table[] = {
    {"sqrt",    py_math_sqrt},
    {"sin",     py_math_sin},
    {"cos",     py_math_cos},
    {"tan",     py_math_tan},
    {"exp",     py_math_exp},
    {"log",     py_math_log},
    {"log2",    py_math_log2},
    {"log10",   py_math_log10},
    {"pow",     0},              /* 2-arg: py_math_pow2 declared below */
    {"abs",     py_math_abs},
    {"floor",   py_math_floor},
    {"ceil",    py_math_ceil},
    {"trunc",   py_math_trunc},
    {"degrees", py_math_degrees},
    {"radians", py_math_radians},
};

static const uint16_t py_math_table_len =
    sizeof(py_math_table) / sizeof(py_math_table[0]);

/* 2-arg pow: exposed as PyBuiltinFn-compatible wrapper
 * (caller will downcast arguments from PyObject *) */
double py_math_pow2(double x, double y) {
    return py_math_pow(x, y);
}

/* Module info accessors (used by VM glue code) */
const PyMathFn *py_math_get_table(uint16_t *out_len) {
    if (out_len) *out_len = py_math_table_len;
    return py_math_table;
}

double py_math_const_pi(void) { return PY_MATH_PI; }
double py_math_const_e(void)  { return PY_MATH_E; }
