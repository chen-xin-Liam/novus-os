/**
 * Novus OS - P-384 ECDSA verification (see p384.h).
 *
 * Same shape as p256.c: fixed 6x64-bit field/scalar arithmetic, no
 * allocation, Jacobian point arithmetic, Fermat inversion. Separate file
 * rather than a templated width because the limb count is baked into the
 * multiply/reduce loops and P-256 stays on its own well-tested copy.
 */
#include "p384.h"

#define L 6   /* limbs per field element / scalar */
#define L2 12 /* limbs of a raw product */

typedef struct { UINT64 v[L]; } fe_t;

static const UINT8 P_BE[48] = {
    0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,
    0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,
    0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xfe,0xff,0xff,0xff,0xff,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0xff,0xff};
static const UINT8 N_BE[48] = {
    0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,
    0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,
    0xc7,0x63,0x4d,0x81,0xf4,0x37,0x2d,0xdf,0x58,0x1a,0x0d,0xb2,
    0x48,0xb0,0xa7,0x7a,0xec,0xec,0x19,0x6a,0xcc,0xc5,0x29,0x73};
static const UINT8 GX_BE[48] = {
    0xaa,0x87,0xca,0x22,0xbe,0x8b,0x05,0x37,0x8e,0xb1,0xc7,0x1e,
    0xf3,0x20,0xad,0x74,0x6e,0x1d,0x3b,0x62,0x8b,0xa7,0x9b,0x98,
    0x59,0xf7,0x41,0xe0,0x82,0x54,0x2a,0x38,0x55,0x02,0xf2,0x5d,
    0xbf,0x55,0x29,0x6c,0x3a,0x54,0x5e,0x38,0x72,0x76,0x0a,0xb7};
static const UINT8 GY_BE[48] = {
    0x36,0x17,0xde,0x4a,0x96,0x26,0x2c,0x6f,0x5d,0x9e,0x98,0xbf,
    0x92,0x92,0xdc,0x29,0xf8,0xf4,0x1d,0xbd,0x28,0x9a,0x14,0x7c,
    0xe9,0xda,0x31,0x13,0xb5,0xf0,0xb8,0xc0,0x0a,0x60,0xb1,0xce,
    0x1d,0x7e,0x81,0x9d,0x7a,0x43,0x1d,0x7c,0x90,0xea,0x0e,0x5f};

static UINT64 PG[L], NG[L], PM2[L], NM2[L];
static int g_ready;

static void be6(const UINT8 *be, UINT64 *v) {
    int i;
    for (i = 0; i < L; i++) v[i] = 0;
    for (i = 0; i < 48; i++) {
        int pos = 47 - i; /* i-th byte from the LSB end */
        v[i >> 3] |= (UINT64)be[pos] << (8 * (i & 7));
    }
}

static void load_consts(void) {
    int i;
    if (g_ready) return;
    be6(P_BE, PG);
    be6(N_BE, NG);
    for (i = 0; i < L; i++) { PM2[i] = PG[i]; NM2[i] = NG[i]; }
    PM2[0] -= 2;
    NM2[0] -= 2;
    g_ready = 1;
}

static void mul_raw(const UINT64 *a, const UINT64 *b, UINT64 *r) {
    int i, j;
    for (i = 0; i < L2; i++) r[i] = 0;
    for (i = 0; i < L; i++) {
        UINT64 carry = 0;
        for (j = 0; j < L; j++) {
            __uint128_t x = (__uint128_t)a[i] * b[j] + r[i + j] + carry;
            r[i + j] = (UINT64)x;
            carry = (UINT64)(x >> 64);
        }
        {
            UINT64 k = (UINT64)(i + L);
            while (carry && k < L2) {
                __uint128_t x = (__uint128_t)r[k] + carry;
                r[k] = (UINT64)x;
                carry = (UINT64)(x >> 64);
                k++;
            }
        }
    }
}

static int cmp6(const UINT64 *a, const UINT64 *b) {
    int i;
    for (i = L - 1; i >= 0; i--) {
        if (a[i] > b[i]) return 1;
        if (a[i] < b[i]) return -1;
    }
    return 0;
}

/* reduce t[0..12) modulo m[0..6) into out[0..6). */
static void reduce12(const UINT64 *t, const UINT64 *m, UINT64 *out) {
    UINT64 R[L + 1];
    int bit, k;
    for (k = 0; k <= L; k++) R[k] = 0;
    for (bit = 64 * L2 - 1; bit >= 0; bit--) {
        UINT64 in = (t[bit >> 6] >> (bit & 63)) & 1u;
        UINT64 carry = in;
        for (k = 0; k <= L; k++) {
            UINT64 nc = R[k] >> 63;
            R[k] = (R[k] << 1) | carry;
            carry = nc;
        }
        if (R[L] != 0 || cmp6(R, m) >= 0) {
            UINT64 borrow = 0;
            for (k = 0; k < L; k++) {
                __uint128_t d = (__uint128_t)R[k] - m[k] - borrow;
                R[k] = (UINT64)d;
                borrow = (UINT64)((d >> 64) & 1);
            }
            R[L] -= borrow;
        }
    }
    for (k = 0; k < L; k++) out[k] = R[k];
}

static void fe_add(fe_t *o, const fe_t *a, const fe_t *b) {
    UINT64 t[L + 1];
    UINT64 carry = 0;
    int i;
    for (i = 0; i < L; i++) {
        __uint128_t x = (__uint128_t)a->v[i] + b->v[i] + carry;
        t[i] = (UINT64)x;
        carry = (UINT64)(x >> 64);
    }
    t[L] = carry;
    if (t[L] || cmp6(t, PG) >= 0) {
        UINT64 borrow = 0;
        for (i = 0; i < L; i++) {
            __uint128_t d = (__uint128_t)t[i] - PG[i] - borrow;
            t[i] = (UINT64)d;
            borrow = (UINT64)((d >> 64) & 1);
        }
    }
    for (i = 0; i < L; i++) o->v[i] = t[i];
}

static void fe_sub(fe_t *o, const fe_t *a, const fe_t *b) {
    UINT64 t[L];
    UINT64 borrow = 0;
    int i;
    for (i = 0; i < L; i++) {
        __uint128_t d = (__uint128_t)a->v[i] - b->v[i] - borrow;
        t[i] = (UINT64)d;
        borrow = (UINT64)((d >> 64) & 1);
    }
    if (borrow) {
        UINT64 carry = 0;
        for (i = 0; i < L; i++) {
            __uint128_t x = (__uint128_t)t[i] + PG[i] + carry;
            t[i] = (UINT64)x;
            carry = (UINT64)(x >> 64);
        }
    }
    for (i = 0; i < L; i++) o->v[i] = t[i];
}

static void fe_mul(fe_t *o, const fe_t *a, const fe_t *b) {
    UINT64 t[L2];
    mul_raw(a->v, b->v, t);
    reduce12(t, PG, o->v);
}

static void fe_sq(fe_t *o, const fe_t *a) { fe_mul(o, a, a); }

static void fe_dbl(fe_t *o, const fe_t *a) { fe_add(o, a, a); }

static int fe_is_zero(const fe_t *a) {
    int i, acc = 0;
    for (i = 0; i < L; i++) acc |= (int)(a->v[i] != 0);
    return acc == 0;
}

static void fe_pow(fe_t *o, const fe_t *base, const UINT64 exp[L]) {
    fe_t r, b;
    int bit;
    r.v[0] = 1;
    for (bit = 1; bit < L; bit++) r.v[bit] = 0;
    b = *base;
    for (bit = 64 * L - 1; bit >= 0; bit--) {
        fe_sq(&r, &r);
        if ((exp[bit >> 6] >> (bit & 63)) & 1u) fe_mul(&r, &r, &b);
    }
    *o = r;
}

static void fe_inv(fe_t *o, const fe_t *a) { fe_pow(o, a, PM2); }

static void mod_mul6(const UINT64 *a, const UINT64 *b, const UINT64 *m,
                     UINT64 *out) {
    UINT64 t[L2];
    mul_raw(a, b, t);
    reduce12(t, m, out);
}

static void mod_pow6(const UINT64 *base, const UINT64 *exp, const UINT64 *m,
                     UINT64 *out) {
    UINT64 r[L], b[L];
    int bit, i;
    r[0] = 1;
    for (i = 1; i < L; i++) r[i] = 0;
    for (i = 0; i < L; i++) b[i] = base[i];
    for (bit = 64 * L - 1; bit >= 0; bit--) {
        mod_mul6(r, r, m, r);
        if ((exp[bit >> 6] >> (bit & 63)) & 1u) mod_mul6(r, b, m, r);
    }
    for (i = 0; i < L; i++) out[i] = r[i];
}

typedef struct { fe_t x, y, z; } jac_t;

static void jac_double(jac_t *o, const jac_t *p) {
    fe_t YY, S, M, Z2, Z4, X2, t, X3, Y3, Z3;
    if (fe_is_zero(&p->z) || fe_is_zero(&p->y)) {
        int i;
        for (i = 0; i < L; i++) o->z.v[i] = 0;
        return;
    }
    fe_sq(&YY, &p->y);
    fe_mul(&S, &p->x, &YY);
    fe_dbl(&S, &S); fe_dbl(&S, &S);              /* S = 4*X*Y^2 */
    fe_sq(&Z2, &p->z);
    fe_sq(&Z4, &Z2);
    fe_sq(&X2, &p->x);
    fe_sub(&t, &X2, &Z4);                         /* X^2 - Z^4 (a=-3) */
    fe_add(&M, &t, &t); fe_add(&M, &M, &t);       /* M = 3*(X^2-Z^4) */
    fe_sq(&X3, &M);
    fe_dbl(&t, &S);
    fe_sub(&X3, &X3, &t);                         /* M^2 - 2S */
    fe_sub(&t, &S, &X3);
    fe_mul(&Y3, &M, &t);
    fe_sq(&t, &YY);
    fe_dbl(&t, &t); fe_dbl(&t, &t); fe_dbl(&t, &t); /* 8*Y^4 */
    fe_sub(&Y3, &Y3, &t);
    fe_mul(&Z3, &p->y, &p->z);
    fe_dbl(&Z3, &Z3);
    o->x = X3; o->y = Y3; o->z = Z3;
}

static void jac_add_mixed(jac_t *o, const jac_t *p, const fe_t *qx, const fe_t *qy) {
    fe_t Z1Z1, U2, S2, H, r, I, J, V, X3, Y3, Z3, t1, t2;
    int i;

    if (fe_is_zero(&p->z)) {
        o->x = *qx; o->y = *qy;
        o->z.v[0] = 1;
        for (i = 1; i < L; i++) o->z.v[i] = 0;
        return;
    }
    fe_sq(&Z1Z1, &p->z);
    fe_mul(&U2, qx, &Z1Z1);
    fe_mul(&S2, qy, &p->z);
    fe_mul(&S2, &S2, &Z1Z1);
    fe_sub(&H, &U2, &p->x);
    fe_sub(&t1, &S2, &p->y);
    fe_dbl(&r, &t1);
    if (fe_is_zero(&H)) {
        if (fe_is_zero(&r)) { jac_double(o, p); return; }
        for (i = 0; i < L; i++) o->z.v[i] = 0;
        return;
    }
    fe_dbl(&t1, &H);
    fe_sq(&I, &t1);
    fe_mul(&J, &H, &I);
    fe_mul(&V, &p->x, &I);
    fe_sq(&X3, &r);
    fe_sub(&X3, &X3, &J);
    fe_dbl(&t1, &V);
    fe_sub(&X3, &X3, &t1);
    fe_sub(&t1, &V, &X3);
    fe_mul(&Y3, &r, &t1);
    fe_mul(&t2, &p->y, &J);
    fe_dbl(&t2, &t2);
    fe_sub(&Y3, &Y3, &t2);
    fe_add(&t1, &p->z, &H);
    fe_sq(&t1, &t1);
    fe_sub(&t1, &t1, &Z1Z1);
    fe_sq(&t2, &H);
    fe_sub(&Z3, &t1, &t2);
    o->x = X3; o->y = Y3; o->z = Z3;
}

static void jac_to_affine(fe_t *ax, fe_t *ay, const jac_t *p, int *inf) {
    fe_t zi, zi2, zi3;
    if (fe_is_zero(&p->z)) { *inf = 1; return; }
    *inf = 0;
    fe_inv(&zi, &p->z);
    fe_sq(&zi2, &zi);
    fe_mul(ax, &p->x, &zi2);
    fe_mul(&zi3, &zi2, &zi);
    fe_mul(ay, &p->y, &zi3);
}

static void scalar_mult(jac_t *r, const UINT64 *k, const fe_t *qx, const fe_t *qy) {
    int bit, i;
    for (i = 0; i < L; i++) r->z.v[i] = 0;
    for (bit = 64 * L - 1; bit >= 0; bit--) {
        jac_double(r, r);
        if ((k[bit >> 6] >> (bit & 63)) & 1u) jac_add_mixed(r, r, qx, qy);
    }
}

INT32 tls_p384_ecdsa_verify(const UINT8 qx_be[48], const UINT8 qy_be[48],
                            const UINT8 r_be[48], const UINT8 s_be[48],
                            const UINT8 hash[48]) {
    UINT64 r[L], s[L], e[L], w[L], u1[L], u2[L];
    fe_t qx, qy, gx, gy;
    jac_t r1, r2, rr;
    fe_t rx, ry;
    int inf;

    load_consts();
    be6(r_be, r); be6(s_be, s); be6(hash, e);
    be6(qx_be, qx.v); be6(qy_be, qy.v);
    be6(GX_BE, gx.v); be6(GY_BE, gy.v);

    /* r, s in [1, n-1] */
    {
        UINT64 zero[L];
        int i;
        for (i = 0; i < L; i++) zero[i] = 0;
        if (cmp6(r, zero) == 0 || cmp6(s, zero) == 0) return -1;
        if (cmp6(r, NG) >= 0 || cmp6(s, NG) >= 0) return -1;
    }
    /* e = hash mod n (one subtraction suffices: n > 2^383) */
    if (cmp6(e, NG) >= 0) {
        UINT64 borrow = 0;
        int i;
        for (i = 0; i < L; i++) {
            __uint128_t d = (__uint128_t)e[i] - NG[i] - borrow;
            e[i] = (UINT64)d;
            borrow = (UINT64)((d >> 64) & 1);
        }
    }
    mod_pow6(s, NM2, NG, w);          /* w = s^-1 mod n */
    mod_mul6(e, w, NG, u1);
    mod_mul6(r, w, NG, u2);

    scalar_mult(&r1, u1, &gx, &gy);
    scalar_mult(&r2, u2, &qx, &qy);

    if (fe_is_zero(&r1.z)) {
        rr = r2;
    } else if (fe_is_zero(&r2.z)) {
        rr = r1;
    } else {
        fe_t ax, ay;
        jac_to_affine(&ax, &ay, &r2, &inf);
        if (inf) { rr = r1; }
        else { jac_add_mixed(&rr, &r1, &ax, &ay); }
    }
    jac_to_affine(&rx, &ry, &rr, &inf);
    if (inf) return -1;

    /* v = rx mod n (rx < p < 2n), then compare with r */
    if (cmp6(rx.v, NG) >= 0) {
        UINT64 borrow = 0;
        int i;
        for (i = 0; i < L; i++) {
            __uint128_t d = (__uint128_t)rx.v[i] - NG[i] - borrow;
            rx.v[i] = (UINT64)d;
            borrow = (UINT64)((d >> 64) & 1);
        }
    }
    return cmp6(rx.v, r) == 0 ? 0 : -1;
}
