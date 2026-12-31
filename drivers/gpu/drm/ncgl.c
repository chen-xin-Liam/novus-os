/*
 * NCOpenGL - CPU-emulated fixed-function OpenGL 1.x subset.
 *
 * Fixed-point pipeline: modelview/projection matrices and vertex coordinates
 * are 16.16; clipping happens in clip space against all six planes; triangles
 * are rasterised on the CPU with barycentric weights, perspective-correct
 * colour/texture coordinates, z-buffer, back-face culling and alpha blending.
 * Nothing here touches a GPU; it is deliberately integer-only so the same
 * source runs in the kernel syscall handler and in host tests.
 */
#define NCGL_NO_INLINE
#ifdef NCGL_HOST
#include <stdlib.h>
#else
#include "kernel.h"
#include "heap.h"
#include "sched.h"
#include "idt.h"
#include "ncgl_kernel.h"
#endif
#include <ncgl/ncgl.h>

#ifdef NCGL_HOST
#define NCGL_PTR_FROM_WORD(type, w) ((type *)(intptr_t)(w))
#else
#define NCGL_PTR_FROM_WORD(type, w) ((type *)(unsigned long)(w))
#endif

#define NCGL_MAX_WIDTH  512
#define NCGL_MAX_HEIGHT 384
#define NCGL_MAX_CONTEXTS 2
#define NCGL_MATRIX_STACK 32
#define NCGL_MAX_TEXTURES 4
#define NCGL_TEX_PIXELS (NCGL_MAX_TEXTURE_SIZE * NCGL_MAX_TEXTURE_SIZE)
#define NCGL_MAX_CLIP 16

#ifdef NCGL_HOST
#define ncgl_malloc malloc
#define ncgl_free free
typedef unsigned long long ncgl_u64;
typedef long long ncgl_i64;
#else
#define ncgl_malloc kmalloc
#define ncgl_free kfree
typedef UINT64 ncgl_u64;
typedef INT64 ncgl_i64;
#endif

typedef struct {
  int w, h;
  int min_filter, mag_filter;
  int wrap_s, wrap_t;
  int uploaded;
  NcGLuint pixels[NCGL_TEX_PIXELS];
} NcGLTexture;

typedef struct {
  NcGLfixed x, y, z;
  NcGLubyte r, g, b, a;
  NcGLfixed u, v;
} NcGLPrimVertex;

typedef struct {
  NcGLfixed x, y, z, w;
  NcGLubyte r, g, b, a;
  NcGLfixed u, v;
} NcGLCV;

typedef struct {
  NcGLfixed sx, sy, sz;
  NcGLfixed invw;
  NcGLfixed r, g, b, a;
  NcGLfixed u, v;
} NcGLSV;

typedef struct {
  int width, height;
  NcGLuint *color;
  NcGLfixed *depth;
  int vp_x, vp_y, vp_w, vp_h;
  int matrix_mode;
  NcGLfixed mat[3][NCGL_MATRIX_STACK][16];
  int mat_top[3];
  NcGLubyte cr, cg, cb, ca;
  NcGLuint clear_color;
  NcGLfixed cu, cv;
  int depth_test;
  int depth_func;
  int cull_face;
  int cull_mode;
  int front_face;
  int blend;
  int blend_src, blend_dst;
  int tex_enabled;
  int bound_tex;
  NcGLTexture tex[NCGL_MAX_TEXTURES];
  int primitive;
  int prim_active;
  int prim_n;
  int strip_parity;
  NcGLPrimVertex prim[4];
  NcGLPrimVertex strip_prev2, strip_prev1;
  NcGLPrimVertex fan_first, fan_prev;
  int line_first_set;
  NcGLPrimVertex line_first, line_prev;
  int error;
  long triangles;
} NcGLContext;

typedef struct {
  int used;
  ncgl_u64 owner;
  int active;
  NcGLContext *ctx;
} NcGLSlot;

static NcGLSlot g_slots[NCGL_MAX_CONTEXTS];

static void ncgl_zero(void *p, unsigned long n) {
  unsigned char *b = (unsigned char *)p;
  while (n--) *b++ = 0;
}

static int ncgl_clamp_ub(int v) {
  return v < 0 ? 0 : (v > 255 ? 255 : v);
}

/* Q16 multiplication with 64-bit intermediate. */
static NcGLfixed fxmul(NcGLfixed a, NcGLfixed b) {
  return (NcGLfixed)(((ncgl_i64)a * (ncgl_i64)b) >> 16);
}

static NcGLfixed fxdiv(NcGLfixed a, NcGLfixed b) {
  ncgl_i64 num;
  if (b == 0) return 0;
  num = ((ncgl_i64)a) << 16;
  return (NcGLfixed)(num / (ncgl_i64)b);
}

static NcGLfixed fx_from_ub(int v) {
  return (NcGLfixed)(((ncgl_i64)v * NCGL_ONE + 127) / 255);
}

static int ub_from_fx(NcGLfixed v) {
  ncgl_i64 x = ((ncgl_i64)v * 255 + (NCGL_ONE / 2)) / NCGL_ONE;
  if (x < 0) return 0;
  if (x > 255) return 255;
  return (int)x;
}

static ncgl_u64 isqrt64(ncgl_u64 n) {
  ncgl_u64 res = 0, bit = (ncgl_u64)1 << 62;
  while (bit > n) bit >>= 2;
  while (bit != 0) {
    if (n >= res + bit) {
      n -= res + bit;
      res = (res >> 1) + bit;
    } else {
      res >>= 1;
    }
    bit >>= 2;
  }
  return res;
}

static void mat_identity(NcGLfixed *m) {
  int i;
  for (i = 0; i < 16; ++i) m[i] = 0;
  m[0] = m[5] = m[10] = m[15] = NCGL_ONE;
}

/* Column-major 4x4 multiply: out = a * b. */
static void mat_mul(NcGLfixed *out, const NcGLfixed *a, const NcGLfixed *b) {
  NcGLfixed tmp[16];
  int c, r, k;
  for (c = 0; c < 4; ++c) {
    for (r = 0; r < 4; ++r) {
      ncgl_i64 acc = 0;
      for (k = 0; k < 4; ++k) {
        acc += (ncgl_i64)a[k * 4 + r] * (ncgl_i64)b[c * 4 + k];
      }
      tmp[c * 4 + r] = (NcGLfixed)(acc >> 16);
    }
  }
  for (k = 0; k < 16; ++k) out[k] = tmp[k];
}

static void mat_apply(const NcGLfixed *m, NcGLfixed x, NcGLfixed y,
                      NcGLfixed z, NcGLfixed w, NcGLfixed *ox,
                      NcGLfixed *oy, NcGLfixed *oz, NcGLfixed *ow) {
  ncgl_i64 ax = (ncgl_i64)m[0] * x + (ncgl_i64)m[4] * y +
                (ncgl_i64)m[8] * z + (ncgl_i64)m[12] * w;
  ncgl_i64 ay = (ncgl_i64)m[1] * x + (ncgl_i64)m[5] * y +
                (ncgl_i64)m[9] * z + (ncgl_i64)m[13] * w;
  ncgl_i64 az = (ncgl_i64)m[2] * x + (ncgl_i64)m[6] * y +
                (ncgl_i64)m[10] * z + (ncgl_i64)m[14] * w;
  ncgl_i64 aw = (ncgl_i64)m[3] * x + (ncgl_i64)m[7] * y +
                (ncgl_i64)m[11] * z + (ncgl_i64)m[15] * w;
  *ox = (NcGLfixed)(ax >> 16);
  *oy = (NcGLfixed)(ay >> 16);
  *oz = (NcGLfixed)(az >> 16);
  *ow = (NcGLfixed)(aw >> 16);
}

/* sin/cos for integer degrees, 16.16 fixed. */
static const int ncgl_sin_tab[91] = {
  0, 1144, 2287, 3430, 4572, 5712, 6850, 7987, 9121, 10252,
  11380, 12505, 13626, 14742, 15855, 16962, 18064, 19161, 20252, 21336,
  22415, 23486, 24550, 25607, 26656, 27697, 28729, 29753, 30767, 31772,
  32768, 33754, 34729, 35693, 36647, 37590, 38521, 39441, 40348, 41243,
  42126, 42995, 43852, 44695, 45525, 46341, 47143, 47930, 48703, 49461,
  50203, 50931, 51643, 52339, 53020, 53684, 54332, 54963, 55578, 56175,
  56756, 57319, 57865, 58393, 58903, 59396, 59870, 60326, 60764, 61183,
  61584, 61966, 62328, 62672, 62997, 63303, 63589, 63856, 64104, 64332,
  64540, 64729, 64898, 65048, 65177, 65287, 65376, 65446, 65496, 65526,
  65536
};

static NcGLfixed ncgl_sin_deg(int deg) {
  int q, r;
  deg %= 360;
  if (deg < 0) deg += 360;
  q = deg / 90;
  r = deg % 90;
  switch (q) {
    case 0: return ncgl_sin_tab[r];
    case 1: return ncgl_sin_tab[90 - r];
    case 2: return -ncgl_sin_tab[r];
    default: return -ncgl_sin_tab[90 - r];
  }
}

static NcGLfixed ncgl_cos_deg(int deg) {
  return ncgl_sin_deg(deg + 90);
}

static NcGLfixed ncgl_deg_from_fixed(NcGLfixed angle) {
  return (NcGLfixed)((angle + (angle >= 0 ? NCGL_ONE / 2 : -NCGL_ONE / 2)) / NCGL_ONE);
}

static void mat_translate(NcGLfixed x, NcGLfixed y, NcGLfixed z, NcGLfixed *m) {
  mat_identity(m);
  m[12] = x; m[13] = y; m[14] = z;
}

static void mat_scale(NcGLfixed x, NcGLfixed y, NcGLfixed z, NcGLfixed *m) {
  mat_identity(m);
  m[0] = x; m[5] = y; m[10] = z;
}

static void mat_rotate(NcGLfixed angle_deg_fx, NcGLfixed ax, NcGLfixed ay,
                       NcGLfixed az, NcGLfixed *m) {
  ncgl_i64 len2 = (ncgl_i64)ax * ax + (ncgl_i64)ay * ay + (ncgl_i64)az * az;
  ncgl_u64 root;
  NcGLfixed nx, ny, nz, c, s, t, deg;
  if (len2 == 0) {
    mat_identity(m);
    return;
  }
  root = isqrt64((ncgl_u64)len2);
  if (root == 0) {
    mat_identity(m);
    return;
  }
  nx = fxdiv(ax, (NcGLfixed)root);
  ny = fxdiv(ay, (NcGLfixed)root);
  nz = fxdiv(az, (NcGLfixed)root);
  deg = ncgl_deg_from_fixed(angle_deg_fx);
  s = ncgl_sin_deg((int)deg);
  c = ncgl_cos_deg((int)deg);
  t = NCGL_ONE - c;
  mat_identity(m);
  m[0] = fxmul(t, fxmul(nx, nx)) + c;
  m[1] = fxmul(t, fxmul(nx, ny)) + fxmul(s, nz);
  m[2] = fxmul(t, fxmul(nx, nz)) - fxmul(s, ny);
  m[4] = fxmul(t, fxmul(nx, ny)) - fxmul(s, nz);
  m[5] = fxmul(t, fxmul(ny, ny)) + c;
  m[6] = fxmul(t, fxmul(ny, nz)) + fxmul(s, nx);
  m[8] = fxmul(t, fxmul(nx, nz)) + fxmul(s, ny);
  m[9] = fxmul(t, fxmul(ny, nz)) - fxmul(s, nx);
  m[10] = fxmul(t, fxmul(nz, nz)) + c;
}

static void mat_ortho(NcGLfixed l, NcGLfixed r, NcGLfixed b, NcGLfixed t, NcGLfixed *m) {
  NcGLfixed n = -NCGL_ONE, f = NCGL_ONE;
  mat_identity(m);
  if (r == l || t == b || f == n) return;
  m[0] = fxdiv(2 * NCGL_ONE, r - l);
  m[5] = fxdiv(2 * NCGL_ONE, t - b);
  m[10] = fxdiv(-2 * NCGL_ONE, f - n);
  m[12] = fxdiv(-(r + l), r - l);
  m[13] = fxdiv(-(t + b), t - b);
  m[14] = fxdiv(-(f + n), f - n);
}

static void mat_perspective(NcGLfixed fovy_fx, NcGLfixed aspect,
                            NcGLfixed nz, NcGLfixed fz, NcGLfixed *m) {
  int half_deg;
  NcGLfixed sinv, cosv, f;
  if (aspect == 0 || nz == fz || nz <= 0 || fz <= 0) {
    mat_identity(m);
    return;
  }
  half_deg = (int)ncgl_deg_from_fixed(fovy_fx / 2);
  sinv = ncgl_sin_deg(half_deg);
  cosv = ncgl_cos_deg(half_deg);
  if (sinv == 0) {
    mat_identity(m);
    return;
  }
  f = fxdiv(cosv, sinv);
  mat_identity(m);
  m[0] = fxdiv(f, aspect);
  m[5] = f;
  m[10] = fxdiv(fz + nz, nz - fz);
  m[11] = -NCGL_ONE;
  m[14] = fxdiv(2 * fxmul(fz, nz), nz - fz);
  m[15] = 0;
}

static void ncgl_set_error(NcGLContext *c, int err) {
  if (c != 0 && c->error == NCGL_NO_ERROR) c->error = err;
}

static void ctx_default_tex(NcGLTexture *t) {
  t->w = 0; t->h = 0;
  t->min_filter = NCGL_NEAREST;
  t->mag_filter = NCGL_NEAREST;
  t->wrap_s = NCGL_REPEAT;
  t->wrap_t = NCGL_REPEAT;
  t->uploaded = 0;
}

static void ctx_init(NcGLContext *c) {
  int i;
  ncgl_zero(c, sizeof(*c));
  c->depth_test = 0;
  c->depth_func = NCGL_LESS;
  c->cull_face = 0;
  c->cull_mode = NCGL_BACK;
  c->front_face = NCGL_CCW;
  c->blend = 0;
  c->blend_src = NCGL_SRC_ALPHA;
  c->blend_dst = NCGL_ONE_MINUS_SRC_ALPHA;
  c->tex_enabled = 0;
  c->bound_tex = 0;
  c->cr = c->cg = c->cb = 255;
  c->ca = 255;
  c->clear_color = 0xFF000000u;
  c->matrix_mode = 0;
  c->error = NCGL_NO_ERROR;
  for (i = 0; i < 3; ++i) {
    c->mat_top[i] = 0;
    mat_identity(c->mat[i][0]);
  }
  for (i = 0; i < NCGL_MAX_TEXTURES; ++i) ctx_default_tex(&c->tex[i]);
}

static int ctx_current_matrix_index(const NcGLContext *c) {
  return c->matrix_mode;
}

static NcGLfixed *ctx_cur_mat(NcGLContext *c) {
  int m = ctx_current_matrix_index(c);
  return c->mat[m][c->mat_top[m]];
}

static int ctx_lookup_slot(int ctx, ncgl_u64 owner) {
  int i;
  if (ctx > 0) {
    if (ctx > NCGL_MAX_CONTEXTS) return -1;
    if (g_slots[ctx - 1].used && g_slots[ctx - 1].owner == owner) return ctx - 1;
    return -1;
  }
  for (i = 0; i < NCGL_MAX_CONTEXTS; ++i) {
    if (g_slots[i].used && g_slots[i].owner == owner && g_slots[i].active) return i;
  }
  for (i = 0; i < NCGL_MAX_CONTEXTS; ++i) {
    if (g_slots[i].used && g_slots[i].owner == owner) return i;
  }
  return -1;
}

static NcGLuint blend_pixel(int blend, int src_f, int dst_f,
                            NcGLuint src, NcGLuint dst, NcGLfixed sa) {
  int sr, sg, sb, sa8, dr, dg, db, da;
  int sf, df;
  if (!blend) return src;
  sr = (int)((src >> 16) & 255u); sg = (int)((src >> 8) & 255u);
  sb = (int)(src & 255u); sa8 = (int)((src >> 24) & 255u);
  dr = (int)((dst >> 16) & 255u); dg = (int)((dst >> 8) & 255u);
  db = (int)(dst & 255u); da = (int)((dst >> 24) & 255u);
  sf = 0; df = 0;
  if (src_f == NCGL_ZERO) sf = 0;
  else if (src_f == NCGL_ONE_FACTOR) sf = NCGL_ONE;
  else if (src_f == NCGL_SRC_ALPHA) sf = sa;
  else if (src_f == NCGL_ONE_MINUS_SRC_ALPHA) sf = NCGL_ONE - sa;
  else sf = NCGL_ONE;
  if (dst_f == NCGL_ZERO) df = 0;
  else if (dst_f == NCGL_ONE_FACTOR) df = NCGL_ONE;
  else if (dst_f == NCGL_SRC_ALPHA) df = sa;
  else if (dst_f == NCGL_ONE_MINUS_SRC_ALPHA) df = NCGL_ONE - sa;
  else df = NCGL_ZERO;
  sr = ncgl_clamp_ub((int)(((ncgl_i64)sr * sf + (ncgl_i64)dr * df) / NCGL_ONE));
  sg = ncgl_clamp_ub((int)(((ncgl_i64)sg * sf + (ncgl_i64)dg * df) / NCGL_ONE));
  sb = ncgl_clamp_ub((int)(((ncgl_i64)sb * sf + (ncgl_i64)db * df) / NCGL_ONE));
  sa8 = ncgl_clamp_ub((int)(((ncgl_i64)sa8 * sf + (ncgl_i64)da * df) / NCGL_ONE));
  if (src_f == NCGL_ONE_MINUS_SRC_ALPHA || dst_f == NCGL_ONE_MINUS_SRC_ALPHA) {
    /* alpha uses the same factors, matching glBlendFunc */
  }
  (void)src_f; (void)dst_f;
  return ((NcGLuint)sa8 << 24) | ((NcGLuint)sr << 16) |
         ((NcGLuint)sg << 8) | (NcGLuint)sb;
}

static int depth_compare(int func, NcGLfixed z, NcGLfixed old) {
  switch (func) {
    case NCGL_NEVER: return 0;
    case NCGL_LESS: return z < old;
    case NCGL_EQUAL: return z == old;
    case NCGL_LEQUAL: return z <= old;
    case NCGL_GREATER: return z > old;
    case NCGL_GEQUAL: return z >= old;
    default: return 1;
  }
}

static int wrap_tex_coord(NcGLfixed coord, int wrap) {
  NcGLfixed v;
  if (wrap == NCGL_CLAMP_TO_EDGE) {
    if (coord < 0) coord = 0;
    if (coord > NCGL_ONE) coord = NCGL_ONE;
    return coord;
  }
  v = coord % NCGL_ONE;
  if (v < 0) v += NCGL_ONE;
  return v;
}

static NcGLuint tex_sample(const NcGLContext *c, NcGLfixed u, NcGLfixed v) {
  const NcGLTexture *t;
  int tx0, ty0, x1, y1;
  NcGLfixed uf, vf, fx, fy;
  NcGLuint p00, p10, p01, p11;
  int filter;
  if (c->bound_tex <= 0 || c->bound_tex > NCGL_MAX_TEXTURES) return 0xFFFFFFFFu;
  t = &c->tex[c->bound_tex - 1];
  if (!t->uploaded || t->w <= 0 || t->h <= 0) return 0xFFFFFFFFu;
  uf = wrap_tex_coord(u, t->wrap_s);
  vf = wrap_tex_coord(v, t->wrap_t);
  filter = (c->tex_enabled ? t->mag_filter : NCGL_NEAREST);
  if (filter == NCGL_LINEAR) {
    ncgl_i64 sx = ((ncgl_i64)uf * t->w) >> 16;
    ncgl_i64 sy = ((ncgl_i64)vf * t->h) >> 16;
    tx0 = (int)sx; ty0 = (int)sy;
    fx = (NcGLfixed)(((ncgl_i64)uf * t->w) & (NCGL_ONE - 1));
    fy = (NcGLfixed)(((ncgl_i64)vf * t->h) & (NCGL_ONE - 1));
    if (t->wrap_s == NCGL_CLAMP_TO_EDGE) {
      if (tx0 >= t->w) tx0 = t->w - 1;
      x1 = tx0;
    } else {
      x1 = (tx0 + 1) % t->w;
    }
    tx0 %= t->w;
    if (tx0 < 0) tx0 += t->w;
    if (t->wrap_t == NCGL_CLAMP_TO_EDGE) {
      if (ty0 >= t->h) ty0 = t->h - 1;
      y1 = ty0;
    } else {
      y1 = (ty0 + 1) % t->h;
    }
    ty0 %= t->h;
    if (ty0 < 0) ty0 += t->h;
    p00 = t->pixels[ty0 * t->w + tx0];
    p10 = t->pixels[ty0 * t->w + x1];
    p01 = t->pixels[y1 * t->w + tx0];
    p11 = t->pixels[y1 * t->w + x1];
    {
      int ch;
      NcGLuint out = 0;
      for (ch = 0; ch < 4; ++ch) {
        int sh = ch * 8;
        int a = (int)((p00 >> sh) & 255u), b = (int)((p10 >> sh) & 255u);
        int d = (int)((p01 >> sh) & 255u), e = (int)((p11 >> sh) & 255u);
        int top = (a * (NCGL_ONE - fx) + b * fx) >> 16;
        int bot = (d * (NCGL_ONE - fx) + e * fx) >> 16;
        int val = (top * (NCGL_ONE - fy) + bot * fy) >> 16;
        out |= ((NcGLuint)ncgl_clamp_ub(val)) << sh;
      }
      return out;
    }
  }
  tx0 = (int)(((ncgl_i64)uf * t->w) >> 16);
  ty0 = (int)(((ncgl_i64)vf * t->h) >> 16);
  if (tx0 < 0) tx0 = 0;
  if (tx0 >= t->w) tx0 = t->w - 1;
  if (ty0 < 0) ty0 = 0;
  if (ty0 >= t->h) ty0 = t->h - 1;
  return t->pixels[ty0 * t->w + tx0];
}

static void px_write(NcGLContext *c, int x, int y, NcGLfixed z,
                     NcGLfixed r, NcGLfixed g, NcGLfixed b, NcGLfixed a,
                     NcGLfixed u, NcGLfixed v) {
  int idx;
  NcGLuint src, dst;
  int rb, gb, bb, ab;
  NcGLfixed sa;
  if (x < 0 || y < 0 || x >= c->width || y >= c->height) return;
  idx = y * c->width + x;
  if (c->depth_test) {
    if (!depth_compare(c->depth_func, z, c->depth[idx])) return;
  }
  rb = ub_from_fx(r);
  gb = ub_from_fx(g);
  bb = ub_from_fx(b);
  ab = ub_from_fx(a);
  if (c->tex_enabled && c->bound_tex > 0) {
    NcGLuint tex = tex_sample(c, u, v);
    if (tex != 0xFFFFFFFFu) {
      int tr = (int)((tex >> 16) & 255u);
      int tg = (int)((tex >> 8) & 255u);
      int tb = (int)(tex & 255u);
      int ta = (int)((tex >> 24) & 255u);
      rb = (rb * tr + 127) / 255;
      gb = (gb * tg + 127) / 255;
      bb = (bb * tb + 127) / 255;
      ab = (ab * ta + 127) / 255;
    }
  }
  src = ((NcGLuint)ab << 24) | ((NcGLuint)rb << 16) |
        ((NcGLuint)gb << 8) | (NcGLuint)bb;
  dst = c->color[idx];
  sa = fx_from_ub(ab);
  if (c->blend) src = blend_pixel(1, c->blend_src, c->blend_dst, src, dst, sa);
  c->color[idx] = src;
  if (c->depth_test) c->depth[idx] = z;
}

static long long plane_dist(const NcGLCV *v, int plane) {
  switch (plane) {
    case 0: return (long long)v->z + v->w;
    case 1: return (long long)v->w - v->z;
    case 2: return (long long)v->x + v->w;
    case 3: return (long long)v->w - v->x;
    case 4: return (long long)v->y + v->w;
    default: return (long long)v->w - v->y;
  }
}

static NcGLCV lerp_cv(const NcGLCV *a, const NcGLCV *b, long long t) {
  NcGLCV o;
  o.x = a->x + (NcGLfixed)(((long long)(b->x - a->x) * t) >> 16);
  o.y = a->y + (NcGLfixed)(((long long)(b->y - a->y) * t) >> 16);
  o.z = a->z + (NcGLfixed)(((long long)(b->z - a->z) * t) >> 16);
  o.w = a->w + (NcGLfixed)(((long long)(b->w - a->w) * t) >> 16);
  o.r = (NcGLubyte)ncgl_clamp_ub((int)((a->r + (((long long)(b->r - a->r) * t) >> 16))));
  o.g = (NcGLubyte)ncgl_clamp_ub((int)((a->g + (((long long)(b->g - a->g) * t) >> 16))));
  o.b = (NcGLubyte)ncgl_clamp_ub((int)((a->b + (((long long)(b->b - a->b) * t) >> 16))));
  o.a = (NcGLubyte)ncgl_clamp_ub((int)((a->a + (((long long)(b->a - a->a) * t) >> 16))));
  o.u = a->u + (NcGLfixed)(((long long)(b->u - a->u) * t) >> 16);
  o.v = a->v + (NcGLfixed)(((long long)(b->v - a->v) * t) >> 16);
  return o;
}

static int clip_poly(const NcGLCV *in, int n, int plane, NcGLCV *out) {
  int i, m = 0;
  NcGLCV s;
  long long ds;
  if (n == 0) return 0;
  s = in[n - 1];
  ds = plane_dist(&s, plane);
  for (i = 0; i < n; ++i) {
    const NcGLCV *e = &in[i];
    long long de = plane_dist(e, plane);
    if (de >= 0) {
      if (ds < 0) {
        long long t = (ds << 16) / (ds - de);
        if (m < NCGL_MAX_CLIP) out[m++] = lerp_cv(&s, e, t);
      }
      if (m < NCGL_MAX_CLIP) out[m++] = *e;
    } else if (ds >= 0) {
      long long t = (ds << 16) / (ds - de);
      if (m < NCGL_MAX_CLIP) out[m++] = lerp_cv(&s, e, t);
    }
    s = *e; ds = de;
  }
  return m;
}

static void project_vertex(const NcGLContext *c, const NcGLCV *v, NcGLSV *o) {
  ncgl_i64 ndc_x, ndc_y, ndc_z;
  o->sx = (NcGLfixed)(((ncgl_i64)v->x << 16) / v->w);
  o->sy = (NcGLfixed)(((ncgl_i64)v->y << 16) / v->w);
  ndc_x = o->sx; ndc_y = o->sy;
  ndc_z = ((ncgl_i64)v->z << 16) / v->w;
  o->sx = (NcGLfixed)(((ncgl_i64)(ndc_x + NCGL_ONE) * c->vp_w) >> 1) +
          (NcGLfixed)(c->vp_x << 16);
  o->sy = (NcGLfixed)(((ncgl_i64)(NCGL_ONE - ndc_y) * c->vp_h) >> 1) +
          (NcGLfixed)(c->vp_y << 16);
  o->sz = (NcGLfixed)((ndc_z + NCGL_ONE) >> 1);
  if (o->sz < 0) o->sz = 0;
  if (o->sz > NCGL_ONE) o->sz = NCGL_ONE;
  o->invw = (NcGLfixed)(((ncgl_i64)NCGL_ONE * NCGL_ONE) / v->w);
  o->r = fx_from_ub(v->r); o->g = fx_from_ub(v->g);
  o->b = fx_from_ub(v->b); o->a = fx_from_ub(v->a);
  o->u = v->u; o->v = v->v;
}

static long long edge_fn(const NcGLSV *a, const NcGLSV *b, NcGLfixed px, NcGLfixed py) {
  return ((long long)b->sx - a->sx) * ((long long)py - a->sy) -
         ((long long)b->sy - a->sy) * ((long long)px - a->sx);
}

static int fx_ceil(int v) {
  return (v + (NCGL_ONE - 1)) >> 16;
}

static void raster_triangle(NcGLContext *c, const NcGLSV *p0,
                            const NcGLSV *p1, const NcGLSV *p2) {
  long long area = edge_fn(p0, p1, p2->sx, p2->sy);
  int pos;
  long long abs_area;
  int minx, maxx, miny, maxy, x, y;
  int cull = 0;
  long long inv;

  if (area == 0) return;
  pos = area > 0;
  if (c->cull_face) {
    int front = (c->front_face == NCGL_CCW) ? (!pos) : pos;
    if (c->cull_mode == NCGL_FRONT_AND_BACK) return;
    if (c->cull_mode == NCGL_BACK && !front) cull = 1;
    if (c->cull_mode == NCGL_FRONT && front) cull = 1;
    if (cull) return;
  }
  abs_area = pos ? area : -area;
  inv = abs_area >> 16;
  if (inv == 0) inv = 1;

  minx = p0->sx; if (p1->sx < minx) minx = p1->sx; if (p2->sx < minx) minx = p2->sx;
  maxx = p0->sx; if (p1->sx > maxx) maxx = p1->sx; if (p2->sx > maxx) maxx = p2->sx;
  miny = p0->sy; if (p1->sy < miny) miny = p1->sy; if (p2->sy < miny) miny = p2->sy;
  maxy = p0->sy; if (p1->sy > maxy) maxy = p1->sy; if (p2->sy > maxy) maxy = p2->sy;
  minx = minx >> 16; miny = miny >> 16;
  maxx = fx_ceil(maxx); maxy = fx_ceil(maxy);
  if (minx < 0) minx = 0;
  if (miny < 0) miny = 0;
  if (maxx > c->width - 1) maxx = c->width - 1;
  if (maxy > c->height - 1) maxy = c->height - 1;
  if (minx > maxx || miny > maxy) return;
  if (c->vp_w <= 0 || c->vp_h <= 0) return;
  if (minx < c->vp_x) minx = c->vp_x;
  if (miny < c->vp_y) miny = c->vp_y;
  if (maxx > c->vp_x + c->vp_w - 1) maxx = c->vp_x + c->vp_w - 1;
  if (maxy > c->vp_y + c->vp_h - 1) maxy = c->vp_y + c->vp_h - 1;
  if (minx > maxx || miny > maxy) return;

  for (y = miny; y <= maxy; ++y) {
    for (x = minx; x <= maxx; ++x) {
      long long e0, e1, e2, c0, c1, c2;
      long long w0, w1, w2, den;
      NcGLfixed px = ((NcGLfixed)x << 16) + (NCGL_ONE / 2);
      NcGLfixed py = ((NcGLfixed)y << 16) + (NCGL_ONE / 2);
      NcGLfixed b0, b1, b2, z;
      NcGLfixed r, g, b, a, u, v;
      e0 = edge_fn(p1, p2, px, py);
      e1 = edge_fn(p2, p0, px, py);
      e2 = edge_fn(p0, p1, px, py);
      c0 = pos ? e0 : -e0;
      c1 = pos ? e1 : -e1;
      c2 = pos ? e2 : -e2;
      if (c0 < 0 || c1 < 0 || c2 < 0) continue;
      b0 = (NcGLfixed)(c0 / inv);
      b1 = (NcGLfixed)(c1 / inv);
      b2 = (NcGLfixed)(c2 / inv);
      if (b0 < 0) b0 = 0;
      if (b1 < 0) b1 = 0;
      if (b2 < 0) b2 = 0;
      z = (NcGLfixed)(((ncgl_i64)b0 * p0->sz + (ncgl_i64)b1 * p1->sz +
                       (ncgl_i64)b2 * p2->sz) >> 16);
      w0 = ((ncgl_i64)b0 * p0->invw) >> 16;
      w1 = ((ncgl_i64)b1 * p1->invw) >> 16;
      w2 = ((ncgl_i64)b2 * p2->invw) >> 16;
      den = w0 + w1 + w2;
      if (den <= 0) den = 1;
      r = (NcGLfixed)(((ncgl_i64)w0 * p0->r + (ncgl_i64)w1 * p1->r +
                       (ncgl_i64)w2 * p2->r) / den);
      g = (NcGLfixed)(((ncgl_i64)w0 * p0->g + (ncgl_i64)w1 * p1->g +
                       (ncgl_i64)w2 * p2->g) / den);
      b = (NcGLfixed)(((ncgl_i64)w0 * p0->b + (ncgl_i64)w1 * p1->b +
                       (ncgl_i64)w2 * p2->b) / den);
      a = (NcGLfixed)(((ncgl_i64)w0 * p0->a + (ncgl_i64)w1 * p1->a +
                       (ncgl_i64)w2 * p2->a) / den);
      u = (NcGLfixed)(((ncgl_i64)w0 * p0->u + (ncgl_i64)w1 * p1->u +
                       (ncgl_i64)w2 * p2->u) / den);
      v = (NcGLfixed)(((ncgl_i64)w0 * p0->v + (ncgl_i64)w1 * p1->v +
                       (ncgl_i64)w2 * p2->v) / den);
      px_write(c, x, y, z, r, g, b, a, u, v);
    }
  }
}

static void emit_vertex_post_clip(NcGLContext *c, const NcGLCV *poly, int n) {
  int i;
  NcGLSV sv[NCGL_MAX_CLIP];
  if (n < 3) return;
  for (i = 0; i < n; ++i) project_vertex(c, &poly[i], &sv[i]);
  for (i = 1; i + 1 < n; ++i) {
    raster_triangle(c, &sv[0], &sv[i], &sv[i + 1]);
    c->triangles++;
  }
}

static void transform_to_clip(const NcGLContext *c, const NcGLPrimVertex *v, NcGLCV *o) {
  NcGLfixed ex, ey, ez, ew, cx, cy, cz, cw;
  mat_apply(c->mat[0][c->mat_top[0]], v->x, v->y, v->z, NCGL_ONE,
            &ex, &ey, &ez, &ew);
  mat_apply(c->mat[1][c->mat_top[1]], ex, ey, ez, ew, &cx, &cy, &cz, &cw);
  o->x = cx; o->y = cy; o->z = cz; o->w = cw;
  o->r = v->r; o->g = v->g; o->b = v->b; o->a = v->a;
  o->u = v->u; o->v = v->v;
}

static void draw_triangle(NcGLContext *c, const NcGLPrimVertex *a,
                          const NcGLPrimVertex *b, const NcGLPrimVertex *d) {
  NcGLCV c0, c1, c2, poly[NCGL_MAX_CLIP], tmp[NCGL_MAX_CLIP];
  int n = 3, plane, i;
  transform_to_clip(c, a, &c0);
  transform_to_clip(c, b, &c1);
  transform_to_clip(c, d, &c2);
  if (c0.w <= 0 || c1.w <= 0 || c2.w <= 0) {
    /* still let the clipper decide for crossing triangles; vertices behind
     * the eye get w<0 and are clipped by the near plane. */
  }
  poly[0] = c0; poly[1] = c1; poly[2] = c2;
  for (plane = 0; plane < 6; ++plane) {
    n = clip_poly(poly, n, plane, tmp);
    if (n < 3) return;
    for (i = 0; i < n; ++i) poly[i] = tmp[i];
  }
  emit_vertex_post_clip(c, poly, n);
}

static void draw_point(NcGLContext *c, const NcGLPrimVertex *v) {
  NcGLCV p, poly[NCGL_MAX_CLIP], tmp[NCGL_MAX_CLIP];
  int plane, n, i;
  NcGLSV sv;
  transform_to_clip(c, v, &p);
  poly[0] = p; n = 1;
  for (plane = 0; plane < 6; ++plane) {
    n = clip_poly(poly, n, plane, tmp);
    if (n < 1) return;
    for (i = 0; i < n; ++i) poly[i] = tmp[i];
  }
  project_vertex(c, &poly[0], &sv);
  px_write(c, sv.sx >> 16, sv.sy >> 16, sv.sz, sv.r, sv.g, sv.b, sv.a, sv.u, sv.v);
}

static int clip_segment(const NcGLCV *a, const NcGLCV *b, NcGLCV *oa, NcGLCV *ob) {
  NcGLCV va = *a, vb = *b;
  int plane;
  for (plane = 0; plane < 6; ++plane) {
    long long da = plane_dist(&va, plane), db = plane_dist(&vb, plane);
    if (da < 0 && db < 0) return 0;
    if (da < 0) {
      long long t = (da << 16) / (da - db);
      va = lerp_cv(&va, &vb, t);
    } else if (db < 0) {
      long long t = (da << 16) / (da - db);
      vb = lerp_cv(&va, &vb, t);
    }
  }
  *oa = va; *ob = vb;
  return 1;
}

static void draw_line(NcGLContext *c, const NcGLPrimVertex *a, const NcGLPrimVertex *b) {
  NcGLCV ca, cb, oa, ob;
  NcGLSV sa, sb;
  int x0, y0, x1, y1, dx, dy, steps, i;
  long long adx, ady;
  transform_to_clip(c, a, &ca);
  transform_to_clip(c, b, &cb);
  if (!clip_segment(&ca, &cb, &oa, &ob)) return;
  project_vertex(c, &oa, &sa);
  project_vertex(c, &ob, &sb);
  x0 = sa.sx >> 16; y0 = sa.sy >> 16;
  x1 = sb.sx >> 16; y1 = sb.sy >> 16;
  dx = x1 - x0; dy = y1 - y0;
  adx = dx < 0 ? -dx : dx;
  ady = dy < 0 ? -dy : dy;
  steps = (int)(adx > ady ? adx : ady);
  if (steps <= 0) {
    px_write(c, x0, y0, sa.sz, sa.r, sa.g, sa.b, sa.a, sa.u, sa.v);
    return;
  }
  for (i = 0; i <= steps; ++i) {
    NcGLfixed t = (NcGLfixed)(((ncgl_i64)i * NCGL_ONE) / steps);
    int x = x0 + (int)(((ncgl_i64)dx * i) / steps);
    int y = y0 + (int)(((ncgl_i64)dy * i) / steps);
    NcGLfixed z = sa.sz + fxmul(sb.sz - sa.sz, t);
    NcGLfixed r = sa.r + fxmul(sb.r - sa.r, t);
    NcGLfixed g = sa.g + fxmul(sb.g - sa.g, t);
    NcGLfixed bl = sa.b + fxmul(sb.b - sa.b, t);
    NcGLfixed al = sa.a + fxmul(sb.a - sa.a, t);
    NcGLfixed u = sa.u + fxmul(sb.u - sa.u, t);
    NcGLfixed v = sa.v + fxmul(sb.v - sa.v, t);
    px_write(c, x, y, z, r, g, bl, al, u, v);
  }
}

static void submit_vertex(NcGLContext *c, const NcGLPrimVertex *v) {
  switch (c->primitive) {
    case NCGL_POINTS:
      draw_point(c, v);
      break;
    case NCGL_LINES:
      if (c->prim_n == 0) {
        c->prim[0] = *v; c->prim_n = 1;
      } else {
        draw_line(c, &c->prim[0], v);
        c->prim_n = 0;
      }
      break;
    case NCGL_LINE_STRIP:
      if (c->prim_n == 0) {
        c->prim[0] = *v; c->prim_n = 1;
      } else {
        draw_line(c, &c->prim[0], v);
        c->prim[0] = *v;
      }
      break;
    case NCGL_LINE_LOOP:
      if (!c->line_first_set) {
        c->line_first = *v; c->line_prev = *v; c->line_first_set = 1;
      } else {
        draw_line(c, &c->line_prev, v);
        c->line_prev = *v;
      }
      break;
    case NCGL_TRIANGLES:
      c->prim[c->prim_n++] = *v;
      if (c->prim_n == 3) {
        draw_triangle(c, &c->prim[0], &c->prim[1], &c->prim[2]);
        c->prim_n = 0;
      }
      break;
    case NCGL_TRIANGLE_STRIP:
      if (c->prim_n == 0) {
        c->strip_prev2 = *v;
        c->prim_n = 1;
      } else if (c->prim_n == 1) {
        c->strip_prev1 = *v;
        c->prim_n = 2;
      } else {
        if (c->strip_parity == 0) {
          draw_triangle(c, &c->strip_prev2, &c->strip_prev1, v);
        } else {
          draw_triangle(c, &c->strip_prev1, &c->strip_prev2, v);
        }
        c->strip_parity ^= 1;
        c->strip_prev2 = c->strip_prev1;
        c->strip_prev1 = *v;
      }
      break;
    case NCGL_TRIANGLE_FAN:
      if (c->prim_n == 0) {
        c->fan_first = *v; c->fan_prev = *v; c->prim_n = 1;
      } else if (c->prim_n == 1) {
        c->fan_prev = *v; c->prim_n = 2;
      } else {
        draw_triangle(c, &c->fan_first, &c->fan_prev, v);
        c->fan_prev = *v;
      }
      break;
    case NCGL_QUADS:
      c->prim[c->prim_n++] = *v;
      if (c->prim_n == 4) {
        draw_triangle(c, &c->prim[0], &c->prim[1], &c->prim[2]);
        draw_triangle(c, &c->prim[0], &c->prim[2], &c->prim[3]);
        c->prim_n = 0;
      }
      break;
    default:
      break;
  }
}

static long ctx_info(NcGLContext *c, int param) {
  if (c == 0) return 0;
  switch (param) {
    case NCGL_INFO_WIDTH: return c->width;
    case NCGL_INFO_HEIGHT: return c->height;
    case NCGL_INFO_TRIANGLES: return c->triangles;
    case NCGL_INFO_VERSION: return NCGL_VERSION;
    case NCGL_INFO_MAX_TEXTURE_SIZE: return NCGL_MAX_TEXTURE_SIZE;
    default: return 0;
  }
}

static long dispatch_ctx(NcGLContext *c, int op, ncgl_word a, ncgl_word b, ncgl_word cc, ncgl_word d) {
  if (c == 0) return -1;
  switch (op) {
    case NCGL_OP_GET_INFO:
      return ctx_info(c, (int)a);
    case NCGL_OP_CLEAR_COLOR:
      c->clear_color = (((NcGLuint)ncgl_clamp_ub((int)d) & 255u) << 24) |
                       (((NcGLuint)ncgl_clamp_ub((int)a) & 255u) << 16) |
                       (((NcGLuint)ncgl_clamp_ub((int)b) & 255u) << 8) |
                       ((NcGLuint)ncgl_clamp_ub((int)cc) & 255u);
      return 0;
    case NCGL_OP_CLEAR: {
      int i, mask = (int)a;
      if (mask & NCGL_COLOR_BUFFER_BIT) {
        for (i = 0; i < c->width * c->height; ++i) c->color[i] = c->clear_color;
      }
      if (mask & NCGL_DEPTH_BUFFER_BIT) {
        for (i = 0; i < c->width * c->height; ++i) c->depth[i] = NCGL_ONE;
      }
      return 0;
    }
    case NCGL_OP_VIEWPORT:
      if ((int)cc <= 0 || (int)d <= 0 || (int)a < 0 || (int)b < 0 ||
          (int)a + (int)cc > c->width || (int)b + (int)d > c->height) {
        ncgl_set_error(c, NCGL_INVALID_VALUE);
        return -1;
      }
      c->vp_x = (int)a; c->vp_y = (int)b; c->vp_w = (int)cc; c->vp_h = (int)d;
      return 0;
    case NCGL_OP_MATRIX_MODE:
      if (a == NCGL_MODELVIEW) c->matrix_mode = 0;
      else if (a == NCGL_PROJECTION) c->matrix_mode = 1;
      else if (a == NCGL_TEXTURE) c->matrix_mode = 2;
      else { ncgl_set_error(c, NCGL_INVALID_ENUM); return -1; }
      return 0;
    case NCGL_OP_LOAD_IDENTITY:
      mat_identity(ctx_cur_mat(c));
      return 0;
    case NCGL_OP_PUSH_MATRIX: {
      int m = c->matrix_mode;
      if (c->mat_top[m] + 1 >= NCGL_MATRIX_STACK) {
        ncgl_set_error(c, NCGL_OUT_OF_MEMORY);
        return -1;
      }
      {
        int i;
        for (i = 0; i < 16; ++i)
          c->mat[m][c->mat_top[m] + 1][i] = c->mat[m][c->mat_top[m]][i];
      }
      c->mat_top[m]++;
      return 0;
    }
    case NCGL_OP_POP_MATRIX: {
      int m = c->matrix_mode;
      if (c->mat_top[m] <= 0) { ncgl_set_error(c, NCGL_INVALID_OPERATION); return -1; }
      c->mat_top[m]--;
      return 0;
    }
    case NCGL_OP_LOAD_MATRIX: {
      const NcGLfixed *m = NCGL_PTR_FROM_WORD(const NcGLfixed, a);
      NcGLfixed *dst = ctx_cur_mat(c);
      int i;
      if (m == 0) { ncgl_set_error(c, NCGL_INVALID_VALUE); return -1; }
      for (i = 0; i < 16; ++i) dst[i] = m[i];
      return 0;
    }
    case NCGL_OP_MULT_MATRIX: {
      const NcGLfixed *m = NCGL_PTR_FROM_WORD(const NcGLfixed, a);
      NcGLfixed prod[16];
      int i;
      if (m == 0) { ncgl_set_error(c, NCGL_INVALID_VALUE); return -1; }
      mat_mul(prod, ctx_cur_mat(c), m);
      for (i = 0; i < 16; ++i) ctx_cur_mat(c)[i] = prod[i];
      return 0;
    }
    case NCGL_OP_TRANSLATE: {
      NcGLfixed t[16], res[16];
      mat_translate((NcGLfixed)a, (NcGLfixed)b, (NcGLfixed)cc, t);
      mat_mul(res, ctx_cur_mat(c), t);
      { int i; for (i = 0; i < 16; ++i) ctx_cur_mat(c)[i] = res[i]; }
      return 0;
    }
    case NCGL_OP_SCALE: {
      NcGLfixed t[16], res[16];
      int i;
      mat_scale((NcGLfixed)a, (NcGLfixed)b, (NcGLfixed)cc, t);
      mat_mul(res, ctx_cur_mat(c), t);
      for (i = 0; i < 16; ++i) ctx_cur_mat(c)[i] = res[i];
      return 0;
    }
    case NCGL_OP_ROTATE: {
      NcGLfixed t[16], res[16];
      int i;
      mat_rotate((NcGLfixed)a, (NcGLfixed)b, (NcGLfixed)cc, (NcGLfixed)d, t);
      mat_mul(res, ctx_cur_mat(c), t);
      for (i = 0; i < 16; ++i) ctx_cur_mat(c)[i] = res[i];
      return 0;
    }
    case NCGL_OP_ORTHO: {
      NcGLfixed t[16], res[16];
      int i;
      mat_ortho((NcGLfixed)a, (NcGLfixed)b, (NcGLfixed)cc, (NcGLfixed)d, t);
      mat_mul(res, ctx_cur_mat(c), t);
      for (i = 0; i < 16; ++i) ctx_cur_mat(c)[i] = res[i];
      return 0;
    }
    case NCGL_OP_PERSPECTIVE: {
      NcGLfixed t[16], res[16];
      int i;
      mat_perspective((NcGLfixed)a, (NcGLfixed)b, (NcGLfixed)cc, (NcGLfixed)d, t);
      mat_mul(res, ctx_cur_mat(c), t);
      for (i = 0; i < 16; ++i) ctx_cur_mat(c)[i] = res[i];
      return 0;
    }
    case NCGL_OP_ENABLE:
    case NCGL_OP_DISABLE: {
      int on = (op == NCGL_OP_ENABLE);
      if (a == NCGL_DEPTH_TEST) c->depth_test = on;
      else if (a == NCGL_BLEND) c->blend = on;
      else if (a == NCGL_CULL_FACE) c->cull_face = on;
      else if (a == NCGL_TEXTURE_2D) c->tex_enabled = on;
      else { ncgl_set_error(c, NCGL_INVALID_ENUM); return -1; }
      return 0;
    }
    case NCGL_OP_DEPTH_FUNC:
      if (a != NCGL_NEVER && a != NCGL_LESS && a != NCGL_EQUAL &&
          a != NCGL_LEQUAL && a != NCGL_GREATER && a != NCGL_GEQUAL &&
          a != NCGL_ALWAYS) { ncgl_set_error(c, NCGL_INVALID_ENUM); return -1; }
      c->depth_func = (int)a;
      return 0;
    case NCGL_OP_CULL_FACE:
      if (a != NCGL_FRONT && a != NCGL_BACK && a != NCGL_FRONT_AND_BACK) {
        ncgl_set_error(c, NCGL_INVALID_ENUM); return -1;
      }
      c->cull_mode = (int)a;
      return 0;
    case NCGL_OP_FRONT_FACE:
      if (a != NCGL_CCW && a != NCGL_CW) { ncgl_set_error(c, NCGL_INVALID_ENUM); return -1; }
      c->front_face = (int)a;
      return 0;
    case NCGL_OP_BLEND_FUNC:
      if ((a != NCGL_ZERO && a != NCGL_ONE_FACTOR && a != NCGL_SRC_ALPHA &&
           a != NCGL_ONE_MINUS_SRC_ALPHA) ||
          (b != NCGL_ZERO && b != NCGL_ONE_FACTOR && b != NCGL_SRC_ALPHA &&
           b != NCGL_ONE_MINUS_SRC_ALPHA)) {
        ncgl_set_error(c, NCGL_INVALID_ENUM); return -1;
      }
      c->blend_src = (int)a; c->blend_dst = (int)b;
      return 0;
    case NCGL_OP_BEGIN:
      if (c->prim_active) { ncgl_set_error(c, NCGL_INVALID_OPERATION); return -1; }
      if (a != NCGL_POINTS && a != NCGL_LINES && a != NCGL_LINE_LOOP &&
          a != NCGL_LINE_STRIP && a != NCGL_TRIANGLES &&
          a != NCGL_TRIANGLE_STRIP && a != NCGL_TRIANGLE_FAN &&
          a != NCGL_QUADS) { ncgl_set_error(c, NCGL_INVALID_ENUM); return -1; }
      c->primitive = (int)a;
      c->prim_active = 1;
      c->prim_n = 0;
      c->strip_parity = 0;
      c->line_first_set = 0;
      return 0;
    case NCGL_OP_END:
      if (!c->prim_active) { ncgl_set_error(c, NCGL_INVALID_OPERATION); return -1; }
      if (c->primitive == NCGL_LINE_LOOP && c->line_first_set) {
        if (c->line_prev.x != c->line_first.x || c->line_prev.y != c->line_first.y ||
            c->line_prev.z != c->line_first.z) {
          draw_line(c, &c->line_prev, &c->line_first);
        }
      }
      c->prim_active = 0;
      c->prim_n = 0;
      return 0;
    case NCGL_OP_COLOR:
      c->cr = (NcGLubyte)ncgl_clamp_ub((int)a);
      c->cg = (NcGLubyte)ncgl_clamp_ub((int)b);
      c->cb = (NcGLubyte)ncgl_clamp_ub((int)cc);
      c->ca = (NcGLubyte)ncgl_clamp_ub((int)d);
      return 0;
    case NCGL_OP_TEX_COORD2:
      c->cu = (NcGLfixed)a; c->cv = (NcGLfixed)b;
      return 0;
    case NCGL_OP_VERTEX2:
    case NCGL_OP_VERTEX3: {
      NcGLPrimVertex v;
      if (!c->prim_active) { ncgl_set_error(c, NCGL_INVALID_OPERATION); return -1; }
      v.x = (NcGLfixed)a; v.y = (NcGLfixed)b;
      v.z = (op == NCGL_OP_VERTEX3) ? (NcGLfixed)cc : 0;
      v.r = c->cr; v.g = c->cg; v.b = c->cb; v.a = c->ca;
      v.u = c->cu; v.v = c->cv;
      submit_vertex(c, &v);
      return 0;
    }
    case NCGL_OP_BIND_TEXTURE:
      if (a < 0 || a > NCGL_MAX_TEXTURES) { ncgl_set_error(c, NCGL_INVALID_VALUE); return -1; }
      c->bound_tex = (int)a;
      return 0;
    case NCGL_OP_LOAD_TEXTURE: {
      NcGLTexture *t;
      const NcGLuint *px = NCGL_PTR_FROM_WORD(const NcGLuint, cc);
      int w = (int)a, h = (int)b, i;
      if (c->bound_tex <= 0 || c->bound_tex > NCGL_MAX_TEXTURES) {
        ncgl_set_error(c, NCGL_INVALID_OPERATION); return -1;
      }
      if (w <= 0 || h <= 0 || w > NCGL_MAX_TEXTURE_SIZE ||
          h > NCGL_MAX_TEXTURE_SIZE || px == 0) {
        ncgl_set_error(c, NCGL_INVALID_VALUE); return -1;
      }
      t = &c->tex[c->bound_tex - 1];
      for (i = 0; i < w * h; ++i) t->pixels[i] = px[i];
      t->w = w; t->h = h; t->uploaded = 1;
      return 0;
    }
    case NCGL_OP_TEX_PARAMETER: {
      NcGLTexture *t;
      if (c->bound_tex <= 0 || c->bound_tex > NCGL_MAX_TEXTURES) {
        ncgl_set_error(c, NCGL_INVALID_OPERATION); return -1;
      }
      t = &c->tex[c->bound_tex - 1];
      if (a == NCGL_TEXTURE_MIN_FILTER) t->min_filter = (int)b;
      else if (a == NCGL_TEXTURE_MAG_FILTER) t->mag_filter = (int)b;
      else if (a == NCGL_TEXTURE_WRAP_S) t->wrap_s = (int)b;
      else if (a == NCGL_TEXTURE_WRAP_T) t->wrap_t = (int)b;
      else { ncgl_set_error(c, NCGL_INVALID_ENUM); return -1; }
      return 0;
    }
    case NCGL_OP_READ_PIXEL: {
      int x = (int)a, y = (int)b;
      if (x < 0 || y < 0 || x >= c->width || y >= c->height) {
        ncgl_set_error(c, NCGL_INVALID_VALUE);
        return 0;
      }
      return (long)c->color[y * c->width + x];
    }
    case NCGL_OP_GET_ERROR: {
      int e = c->error;
      c->error = NCGL_NO_ERROR;
      return e;
    }
    default:
      ncgl_set_error(c, NCGL_INVALID_ENUM);
      return -1;
  }
}

static NcGLContext *ctx_alloc(int width, int height) {
  NcGLContext *c;
  if (width <= 0 || height <= 0 || width > NCGL_MAX_WIDTH || height > NCGL_MAX_HEIGHT)
    return 0;
  c = (NcGLContext *)ncgl_malloc(sizeof(NcGLContext));
  if (c == 0) return 0;
  ctx_init(c);
  c->width = width; c->height = height;
  c->vp_x = 0; c->vp_y = 0; c->vp_w = width; c->vp_h = height;
  c->color = (NcGLuint *)ncgl_malloc((unsigned long)(width * height) * sizeof(NcGLuint));
  c->depth = (NcGLfixed *)ncgl_malloc((unsigned long)(width * height) * sizeof(NcGLfixed));
  if (c->color == 0 || c->depth == 0) {
    if (c->color != 0) ncgl_free(c->color);
    if (c->depth != 0) ncgl_free(c->depth);
    ncgl_free(c);
    return 0;
  }
  {
    int i;
    for (i = 0; i < width * height; ++i) {
      c->color[i] = c->clear_color;
      c->depth[i] = NCGL_ONE;
    }
  }
  return c;
}

static void ctx_free(NcGLContext *c) {
  if (c == 0) return;
  if (c->color != 0) ncgl_free(c->color);
  if (c->depth != 0) ncgl_free(c->depth);
  ncgl_free(c);
}

static long ncgl_call_owner(int op, int ctx, ncgl_word a, ncgl_word b, ncgl_word c, ncgl_word d,
                            ncgl_u64 owner) {
  int slot;
  if (op == NCGL_OP_CREATE) {
    int i;
    NcGLContext *nc;
    for (i = 0; i < NCGL_MAX_CONTEXTS; ++i) {
      if (!g_slots[i].used) break;
    }
    if (i >= NCGL_MAX_CONTEXTS) return 0;
    nc = ctx_alloc((int)a, (int)b);
    if (nc == 0) return 0;
    g_slots[i].ctx = nc;
    g_slots[i].used = 1;
    g_slots[i].owner = owner;
    g_slots[i].active = 1;
    {
      int j;
      for (j = 0; j < NCGL_MAX_CONTEXTS; ++j) {
        if (j != i && g_slots[j].used && g_slots[j].owner == owner)
          g_slots[j].active = 0;
      }
    }
    return i + 1;
  }
  slot = ctx_lookup_slot(ctx, owner);
  if (slot < 0) {
    if (op == NCGL_OP_GET_ERROR) return NCGL_INVALID_OPERATION;
    return -1;
  }
  if (op == NCGL_OP_DESTROY) {
    ctx_free(g_slots[slot].ctx);
    g_slots[slot].ctx = 0;
    g_slots[slot].used = 0;
    g_slots[slot].active = 0;
    return 0;
  }
  if (op == NCGL_OP_MAKE_CURRENT) {
    int i;
    for (i = 0; i < NCGL_MAX_CONTEXTS; ++i) {
      if (i != slot && g_slots[i].used && g_slots[i].owner == owner)
        g_slots[i].active = 0;
    }
    g_slots[slot].active = 1;
    return 0;
  }
  return dispatch_ctx(g_slots[slot].ctx, op, a, b, c, d);
}

ncgl_word ncgl_call(int op, int ctx, ncgl_word a, ncgl_word b, ncgl_word c, ncgl_word d) {
  return ncgl_call_owner(op, ctx, a, b, c, d, 0);
}

#ifndef NCGL_HOST
void ncgl_sys_call(trap_frame_t *f) {
  task_t *t = sched_current();
  ncgl_u64 owner = (t != 0) ? t->pid : 0;
  int op = (int)f->rdi;
  int ctx = (int)f->rsi;
  long a = (long)f->rdx;
  long b = (long)f->r10;
  long c = (long)f->r8;
  long d = (long)f->r9;
  if (t == 0) {
    f->rax = (UINT64)(INT64)-1;
    return;
  }
  if (op == NCGL_OP_LOAD_MATRIX || op == NCGL_OP_MULT_MATRIX) {
    NcGLfixed mbuf[16];
    if (a != 0) {
      if (user_copy(t->cr3, (UINT64)a, mbuf, sizeof(mbuf), 0) != 0) {
        f->rax = (UINT64)(INT64)-1;
        return;
      }
      a = (long)(unsigned long)mbuf;
    }
  } else if (op == NCGL_OP_LOAD_TEXTURE) {
    int w = (int)a, h = (int)b;
    NcGLuint *px = 0;
    if (c != 0 && w > 0 && h > 0 && w <= NCGL_MAX_TEXTURE_SIZE &&
        h <= NCGL_MAX_TEXTURE_SIZE) {
      UINT64 bytes = (UINT64)w * (UINT64)h * 4u;
      px = (NcGLuint *)kmalloc(bytes);
      if (px == 0 || user_copy(t->cr3, (UINT64)c, px, bytes, 0) != 0) {
        if (px != 0) kfree(px);
        f->rax = (UINT64)(INT64)-1;
        return;
      }
      c = (long)(unsigned long)px;
    }
    f->rax = (UINT64)(INT64)ncgl_call_owner(op, ctx, a, b, c, d, owner);
    if (px != 0) kfree(px);
    return;
  }
  f->rax = (UINT64)(INT64)ncgl_call_owner(op, ctx, a, b, c, d, owner);
}

static int core_selftest(void) {
  int ctx, ok;
  ctx = (int)ncgl_call_owner(NCGL_OP_CREATE, 0, 32, 32, 0, 0, 0xFFFFFFFFu);
  if (ctx <= 0) return -1;
  ncgl_call_owner(NCGL_OP_MAKE_CURRENT, ctx, 0, 0, 0, 0, 0xFFFFFFFFu);
  ncgl_call_owner(NCGL_OP_VIEWPORT, 0, 0, 0, 32, 32, 0xFFFFFFFFu);
  ncgl_call_owner(NCGL_OP_CLEAR_COLOR, 0, 0, 0, 0, 255, 0xFFFFFFFFu);
  ncgl_call_owner(NCGL_OP_CLEAR, 0, NCGL_COLOR_BUFFER_BIT | NCGL_DEPTH_BUFFER_BIT, 0, 0, 0, 0xFFFFFFFFu);
  ncgl_call_owner(NCGL_OP_MATRIX_MODE, 0, NCGL_PROJECTION, 0, 0, 0, 0xFFFFFFFFu);
  ncgl_call_owner(NCGL_OP_LOAD_IDENTITY, 0, 0, 0, 0, 0, 0xFFFFFFFFu);
  ncgl_call_owner(NCGL_OP_ORTHO, 0, 0, 32 * NCGL_ONE, 32 * NCGL_ONE, 0, 0xFFFFFFFFu);
  ncgl_call_owner(NCGL_OP_MATRIX_MODE, 0, NCGL_MODELVIEW, 0, 0, 0, 0xFFFFFFFFu);
  ncgl_call_owner(NCGL_OP_COLOR, 0, 255, 0, 0, 255, 0xFFFFFFFFu);
  ncgl_call_owner(NCGL_OP_BEGIN, 0, NCGL_TRIANGLES, 0, 0, 0, 0xFFFFFFFFu);
  ncgl_call_owner(NCGL_OP_VERTEX3, 0, 4 * NCGL_ONE, 4 * NCGL_ONE, 0, 0, 0xFFFFFFFFu);
  ncgl_call_owner(NCGL_OP_VERTEX3, 0, 28 * NCGL_ONE, 4 * NCGL_ONE, 0, 0, 0xFFFFFFFFu);
  ncgl_call_owner(NCGL_OP_VERTEX3, 0, 16 * NCGL_ONE, 28 * NCGL_ONE, 0, 0, 0xFFFFFFFFu);
  ncgl_call_owner(NCGL_OP_END, 0, 0, 0, 0, 0, 0xFFFFFFFFu);
  ok = (ncgl_call_owner(NCGL_OP_READ_PIXEL, 0, 16, 16, 0, 0, 0xFFFFFFFFu) == 0xFFFF0000u);
  ncgl_call_owner(NCGL_OP_DESTROY, ctx, 0, 0, 0, 0, 0xFFFFFFFFu);
  return ok ? 0 : -1;
}

void ncgl_init(void) {
  int i;
  for (i = 0; i < NCGL_MAX_CONTEXTS; ++i) {
    g_slots[i].used = 0;
    g_slots[i].ctx = 0;
    g_slots[i].owner = 0;
    g_slots[i].active = 0;
  }
  if (core_selftest() == 0) {
    kputs("[NCGL] NCOpenGL 1.1 CPU renderer ready (selftest PASS)\n");
  } else {
    kputs("[NCGL] selftest FAIL\n");
  }
}
#endif /* !NCGL_HOST */
