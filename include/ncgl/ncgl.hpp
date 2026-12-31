/*
 * NCOpenGL C++ convenience wrapper.
 *
 * The underlying renderer is integer-only so cppcc (which has no float
 * support) can call it through <ncgl/ncgl.h>.  Host and normal C++ code can
 * include this header for float-friendly helpers; under cppcc the float
 * helpers are omitted and only the C header API is visible.
 */
#ifndef NOVUS_NCGL_HPP
#define NOVUS_NCGL_HPP

#include "ncgl.h"

#ifndef __cppcc__
namespace ncgl {

static inline NcGLfixed fixed_from_float(float v) {
    float scaled = v * 65536.0f;
    if (scaled > 2147483000.0f) return 2147483000;
    if (scaled < -2147483000.0f) return -2147483000;
    return (NcGLfixed)(scaled >= 0.0f ? scaled + 0.5f : scaled - 0.5f);
}

static inline float float_from_fixed(NcGLfixed v) {
    return (float)v / 65536.0f;
}

class Context {
public:
    Context(int width, int height) : id_(ncglCreateContext(width, height)) {}
    ~Context() { if (id_ > 0) ncglDestroyContext(id_); }

    Context(const Context &) = delete;
    Context &operator=(const Context &) = delete;

    bool valid() const { return id_ > 0; }
    int id() const { return id_; }
    bool makeCurrent() const {
        if (id_ <= 0) return false;
        ncglMakeCurrent(id_);
        return true;
    }

    void viewport(int x, int y, int w, int h) { ncglViewport(x, y, w, h); }
    void clearColor(int r, int g, int b, int a = 255) { ncglClearColor8(r, g, b, a); }
    void clearColor(float r, float g, float b, float a = 1.0f) {
        ncglClearColor8((int)(r * 255.0f + 0.5f), (int)(g * 255.0f + 0.5f),
                        (int)(b * 255.0f + 0.5f), (int)(a * 255.0f + 0.5f));
    }
    void clear(int mask = NCGL_COLOR_BUFFER_BIT | NCGL_DEPTH_BUFFER_BIT) { ncglClear(mask); }

    void matrixMode(int mode) { ncglMatrixMode(mode); }
    void loadIdentity() { ncglLoadIdentity(); }
    void pushMatrix() { ncglPushMatrix(); }
    void popMatrix() { ncglPopMatrix(); }
    void translate(float x, float y, float z = 0.0f) {
        ncglTranslatex(fixed_from_float(x), fixed_from_float(y), fixed_from_float(z));
    }
    void scale(float x, float y, float z = 1.0f) {
        ncglScalex(fixed_from_float(x), fixed_from_float(y), fixed_from_float(z));
    }
    void rotate(float angle_deg, float x, float y, float z) {
        ncglRotatex(fixed_from_float(angle_deg), fixed_from_float(x),
                    fixed_from_float(y), fixed_from_float(z));
    }
    void ortho(float left, float right, float bottom, float top) {
        ncglOrthox(fixed_from_float(left), fixed_from_float(right),
                   fixed_from_float(bottom), fixed_from_float(top));
    }
    void perspective(float fovy_deg, float aspect, float near_z, float far_z) {
        ncglPerspectivex(fixed_from_float(fovy_deg), fixed_from_float(aspect),
                         fixed_from_float(near_z), fixed_from_float(far_z));
    }

    void enable(int cap) { ncglEnable(cap); }
    void disable(int cap) { ncglDisable(cap); }
    void depthFunc(int func) { ncglDepthFunc(func); }
    void cullFace(int mode) { ncglCullFace(mode); }
    void frontFace(int mode) { ncglFrontFace(mode); }
    void blendFunc(int src, int dst) { ncglBlendFunc(src, dst); }

    void begin(int mode) { ncglBegin(mode); }
    void end() { ncglEnd(); }
    void color(int r, int g, int b, int a = 255) { ncglColor4ub(r, g, b, a); }
    void texCoord(float u, float v) {
        ncglTexCoord2x(fixed_from_float(u), fixed_from_float(v));
    }
    void vertex(float x, float y, float z = 0.0f) {
        ncglVertex3x(fixed_from_float(x), fixed_from_float(y), fixed_from_float(z));
    }

    void bindTexture(int tex) { ncglBindTexture(tex); }
    void texImage2D(int w, int h, const NcGLuint *pixels) { ncglTexImage2D(w, h, pixels); }
    void texParameteri(int pname, int param) { ncglTexParameteri(pname, param); }
    NcGLuint readPixel(int x, int y) { return ncglReadPixel(x, y); }
    int getError() { return ncglGetError(); }
    int info(int param) { return ncglGetInfo(param); }

private:
    int id_;
};

} // namespace ncgl
#endif /* !__cppcc__ */

#endif /* NOVUS_NCGL_HPP */
