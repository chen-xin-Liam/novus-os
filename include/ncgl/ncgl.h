/*
 * NCOpenGL - CPU-emulated OpenGL subset for Novus OS.
 *
 * The public ABI is a single fixed-point entry point, ncgl_call(), so the
 * same header works for native host programs (linked with ncgl.c), for
 * cppcc-compiled NUC programs (where ncgl_call is a compiler builtin that
 * issues SYS_NCGL) and for kernel-side self tests.  Coordinates, matrix
 * elements, texture coordinates and angles are signed 16.16 fixed point;
 * colours are 8-bit channels; pixels are 0xAARRGGBB.
 */
#ifndef NOVUS_NCGL_H
#define NOVUS_NCGL_H

#ifdef NCGL_HOST
#include <stdint.h>
typedef intptr_t ncgl_word;
#define NCGL_WORD_FROM_PTR(p) ((ncgl_word)(intptr_t)(p))
#else
#define ncgl_word long
#define NCGL_WORD_FROM_PTR(p) ((long)(p))
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef signed int   NcGLfixed;
typedef signed int   NcGLint;
typedef unsigned int NcGLuint;
typedef int          NcGLenum;
typedef unsigned char NcGLubyte;

#define NCGL_ONE 65536
#define NCGL_VERSION 0x0101
#define NCGL_MAX_TEXTURE_SIZE 64

/* Matrix modes (OpenGL values). */
#define NCGL_MODELVIEW   0x1700
#define NCGL_PROJECTION  0x1701
#define NCGL_TEXTURE     0x1702

/* Clear mask bits. */
#define NCGL_COLOR_BUFFER_BIT 0x4000
#define NCGL_DEPTH_BUFFER_BIT 0x0100

/* Primitive modes. */
#define NCGL_POINTS         0x0000
#define NCGL_LINES          0x0001
#define NCGL_LINE_LOOP      0x0002
#define NCGL_LINE_STRIP     0x0003
#define NCGL_TRIANGLES      0x0004
#define NCGL_TRIANGLE_STRIP 0x0005
#define NCGL_TRIANGLE_FAN   0x0006
#define NCGL_QUADS          0x0007

/* Capabilities. */
#define NCGL_DEPTH_TEST 0x0B71
#define NCGL_BLEND      0x0BE2
#define NCGL_CULL_FACE  0x0B44
#define NCGL_TEXTURE_2D 0x0DE1

/* Comparison / face / blend enums. */
#define NCGL_NEVER      0x0200
#define NCGL_LESS       0x0201
#define NCGL_EQUAL      0x0202
#define NCGL_LEQUAL     0x0203
#define NCGL_GREATER    0x0204
#define NCGL_GEQUAL     0x0206
#define NCGL_ALWAYS     0x0207
#define NCGL_FRONT      0x0404
#define NCGL_BACK       0x0405
#define NCGL_FRONT_AND_BACK 0x0408
#define NCGL_CCW        0x0901
#define NCGL_CW         0x0900
#define NCGL_ZERO       0x0000
#define NCGL_ONE_FACTOR 0x0001
#define NCGL_SRC_ALPHA  0x0302
#define NCGL_ONE_MINUS_SRC_ALPHA 0x0303

/* Texture parameters. */
#define NCGL_NEAREST         0x2600
#define NCGL_LINEAR          0x2601
#define NCGL_REPEAT          0x2901
#define NCGL_CLAMP_TO_EDGE   0x812F
#define NCGL_TEXTURE_MIN_FILTER 0x2801
#define NCGL_TEXTURE_MAG_FILTER 0x2800
#define NCGL_TEXTURE_WRAP_S 0x2802
#define NCGL_TEXTURE_WRAP_T 0x2803

/* Errors. */
#define NCGL_NO_ERROR          0x0000
#define NCGL_INVALID_ENUM      0x0500
#define NCGL_INVALID_VALUE     0x0501
#define NCGL_INVALID_OPERATION 0x0502
#define NCGL_OUT_OF_MEMORY     0x0505

/* ncglGetInfo parameter ids. */
#define NCGL_INFO_WIDTH     1
#define NCGL_INFO_HEIGHT    2
#define NCGL_INFO_TRIANGLES 3
#define NCGL_INFO_VERSION   4
#define NCGL_INFO_MAX_TEXTURE_SIZE 5

/* Stable ABI opcodes. */
enum {
    NCGL_OP_CREATE = 1,
    NCGL_OP_DESTROY,
    NCGL_OP_MAKE_CURRENT,
    NCGL_OP_GET_INFO,
    NCGL_OP_CLEAR_COLOR,
    NCGL_OP_CLEAR,
    NCGL_OP_VIEWPORT,
    NCGL_OP_MATRIX_MODE,
    NCGL_OP_LOAD_IDENTITY,
    NCGL_OP_PUSH_MATRIX,
    NCGL_OP_POP_MATRIX,
    NCGL_OP_LOAD_MATRIX,
    NCGL_OP_MULT_MATRIX,
    NCGL_OP_TRANSLATE,
    NCGL_OP_SCALE,
    NCGL_OP_ROTATE,
    NCGL_OP_ORTHO,
    NCGL_OP_PERSPECTIVE,
    NCGL_OP_ENABLE,
    NCGL_OP_DISABLE,
    NCGL_OP_DEPTH_FUNC,
    NCGL_OP_CULL_FACE,
    NCGL_OP_FRONT_FACE,
    NCGL_OP_BLEND_FUNC,
    NCGL_OP_BEGIN,
    NCGL_OP_END,
    NCGL_OP_COLOR,
    NCGL_OP_VERTEX2,
    NCGL_OP_VERTEX3,
    NCGL_OP_TEX_COORD2,
    NCGL_OP_BIND_TEXTURE,
    NCGL_OP_LOAD_TEXTURE,
    NCGL_OP_TEX_PARAMETER,
    NCGL_OP_READ_PIXEL,
    NCGL_OP_GET_ERROR
};

/* Low-level ABI.  ctx == 0 selects the current context. */
ncgl_word ncgl_call(int op, int ctx, ncgl_word a, ncgl_word b, ncgl_word c, ncgl_word d);

#ifndef NCGL_NO_INLINE
static inline int ncglCreateContext(int width, int height) {
    return (int)ncgl_call(NCGL_OP_CREATE, 0, (long)width, (long)height, 0, 0);
}
static inline void ncglDestroyContext(int ctx) {
    (void)ncgl_call(NCGL_OP_DESTROY, ctx, 0, 0, 0, 0);
}
static inline void ncglMakeCurrent(int ctx) {
    (void)ncgl_call(NCGL_OP_MAKE_CURRENT, ctx, 0, 0, 0, 0);
}
static inline int ncglGetInfo(int param) {
    return (int)ncgl_call(NCGL_OP_GET_INFO, 0, (long)param, 0, 0, 0);
}
static inline void ncglClearColor8(int r, int g, int b, int a) {
    (void)ncgl_call(NCGL_OP_CLEAR_COLOR, 0, (long)r, (long)g, (long)b, (long)a);
}
static inline int ncgl_fixed_to_ub(NcGLfixed v) {
    return v <= 0 ? 0 : (v >= NCGL_ONE ? 255 : (v >> 8));
}
static inline void ncglClearColorx(NcGLfixed r, NcGLfixed g, NcGLfixed b, NcGLfixed a) {
    (void)ncgl_call(NCGL_OP_CLEAR_COLOR, 0,
                    (long)ncgl_fixed_to_ub(r), (long)ncgl_fixed_to_ub(g),
                    (long)ncgl_fixed_to_ub(b), (long)ncgl_fixed_to_ub(a));
}
static inline void ncglClear(int mask) {
    (void)ncgl_call(NCGL_OP_CLEAR, 0, (long)mask, 0, 0, 0);
}
static inline void ncglViewport(int x, int y, int w, int h) {
    (void)ncgl_call(NCGL_OP_VIEWPORT, 0, (long)x, (long)y, (long)w, (long)h);
}
static inline void ncglMatrixMode(int mode) {
    (void)ncgl_call(NCGL_OP_MATRIX_MODE, 0, (long)mode, 0, 0, 0);
}
static inline void ncglLoadIdentity(void) {
    (void)ncgl_call(NCGL_OP_LOAD_IDENTITY, 0, 0, 0, 0, 0);
}
static inline void ncglPushMatrix(void) {
    (void)ncgl_call(NCGL_OP_PUSH_MATRIX, 0, 0, 0, 0, 0);
}
static inline void ncglPopMatrix(void) {
    (void)ncgl_call(NCGL_OP_POP_MATRIX, 0, 0, 0, 0, 0);
}
static inline void ncglLoadMatrixx(const NcGLfixed *m) {
    (void)ncgl_call(NCGL_OP_LOAD_MATRIX, 0, NCGL_WORD_FROM_PTR(m), 0, 0, 0);
}
static inline void ncglMultMatrixx(const NcGLfixed *m) {
    (void)ncgl_call(NCGL_OP_MULT_MATRIX, 0, NCGL_WORD_FROM_PTR(m), 0, 0, 0);
}
static inline void ncglTranslatex(NcGLfixed x, NcGLfixed y, NcGLfixed z) {
    (void)ncgl_call(NCGL_OP_TRANSLATE, 0, (long)x, (long)y, (long)z, 0);
}
static inline void ncglScalex(NcGLfixed x, NcGLfixed y, NcGLfixed z) {
    (void)ncgl_call(NCGL_OP_SCALE, 0, (long)x, (long)y, (long)z, 0);
}
static inline void ncglRotatex(NcGLfixed angle_deg, NcGLfixed x, NcGLfixed y, NcGLfixed z) {
    (void)ncgl_call(NCGL_OP_ROTATE, 0, (long)angle_deg, (long)x, (long)y, (long)z);
}
static inline void ncglOrthox(NcGLfixed left, NcGLfixed right, NcGLfixed bottom, NcGLfixed top) {
    (void)ncgl_call(NCGL_OP_ORTHO, 0, (long)left, (long)right, (long)bottom, (long)top);
}
static inline void ncglPerspectivex(NcGLfixed fovy_deg, NcGLfixed aspect,
                                    NcGLfixed near_z, NcGLfixed far_z) {
    (void)ncgl_call(NCGL_OP_PERSPECTIVE, 0, (long)fovy_deg, (long)aspect,
                    (long)near_z, (long)far_z);
}
static inline void ncglEnable(int cap) {
    (void)ncgl_call(NCGL_OP_ENABLE, 0, (long)cap, 0, 0, 0);
}
static inline void ncglDisable(int cap) {
    (void)ncgl_call(NCGL_OP_DISABLE, 0, (long)cap, 0, 0, 0);
}
static inline void ncglDepthFunc(int func) {
    (void)ncgl_call(NCGL_OP_DEPTH_FUNC, 0, (long)func, 0, 0, 0);
}
static inline void ncglCullFace(int mode) {
    (void)ncgl_call(NCGL_OP_CULL_FACE, 0, (long)mode, 0, 0, 0);
}
static inline void ncglFrontFace(int mode) {
    (void)ncgl_call(NCGL_OP_FRONT_FACE, 0, (long)mode, 0, 0, 0);
}
static inline void ncglBlendFunc(int src, int dst) {
    (void)ncgl_call(NCGL_OP_BLEND_FUNC, 0, (long)src, (long)dst, 0, 0);
}
static inline void ncglBegin(int mode) {
    (void)ncgl_call(NCGL_OP_BEGIN, 0, (long)mode, 0, 0, 0);
}
static inline void ncglEnd(void) {
    (void)ncgl_call(NCGL_OP_END, 0, 0, 0, 0, 0);
}
static inline void ncglColor4ub(int r, int g, int b, int a) {
    (void)ncgl_call(NCGL_OP_COLOR, 0, (long)r, (long)g, (long)b, (long)a);
}
static inline void ncglVertex2x(NcGLfixed x, NcGLfixed y) {
    (void)ncgl_call(NCGL_OP_VERTEX2, 0, (long)x, (long)y, 0, 0);
}
static inline void ncglVertex3x(NcGLfixed x, NcGLfixed y, NcGLfixed z) {
    (void)ncgl_call(NCGL_OP_VERTEX3, 0, (long)x, (long)y, (long)z, 0);
}
static inline void ncglTexCoord2x(NcGLfixed u, NcGLfixed v) {
    (void)ncgl_call(NCGL_OP_TEX_COORD2, 0, (long)u, (long)v, 0, 0);
}
static inline void ncglBindTexture(int tex) {
    (void)ncgl_call(NCGL_OP_BIND_TEXTURE, 0, (long)tex, 0, 0, 0);
}
static inline void ncglTexImage2D(int width, int height, const NcGLuint *pixels) {
    (void)ncgl_call(NCGL_OP_LOAD_TEXTURE, 0, (long)width, (long)height,
                    NCGL_WORD_FROM_PTR(pixels), 0);
}
static inline void ncglTexParameteri(int pname, int param) {
    (void)ncgl_call(NCGL_OP_TEX_PARAMETER, 0, (long)pname, (long)param, 0, 0);
}
static inline NcGLuint ncglReadPixel(int x, int y) {
    return (NcGLuint)ncgl_call(NCGL_OP_READ_PIXEL, 0, (long)x, (long)y, 0, 0);
}
static inline int ncglGetError(void) {
    return (int)ncgl_call(NCGL_OP_GET_ERROR, 0, 0, 0, 0, 0);
}
#endif /* NCGL_NO_INLINE */

#ifdef __cplusplus
}
#endif

#endif /* NOVUS_NCGL_H */
