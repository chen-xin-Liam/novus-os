// NCOpenGL triangle demo for cppcc (NUC target).
// Build: cppcc -I include examples/ncgl_triangle.cc -o ncgl_triangle.nuc
// The header is integer-only, so it compiles without float support.
#include <ncgl/ncgl.h>

static int check_pixel(NcGLuint got, NcGLuint want) {
    return got == want;
}

int main() {
    int ctx = ncglCreateContext(64, 64);
    if (ctx <= 0) {
        novus_write("ncgl: create failed\n", 20);
        return 1;
    }
    ncglMakeCurrent(ctx);
    ncglViewport(0, 0, 64, 64);
    ncglClearColor8(0, 0, 0, 255);
    ncglClear(NCGL_COLOR_BUFFER_BIT | NCGL_DEPTH_BUFFER_BIT);

    ncglMatrixMode(NCGL_PROJECTION);
    ncglLoadIdentity();
    ncglOrthox(0, 64 * NCGL_ONE, 64 * NCGL_ONE, 0);
    ncglMatrixMode(NCGL_MODELVIEW);
    ncglLoadIdentity();

    ncglColor4ub(255, 64, 0, 255);
    ncglBegin(NCGL_TRIANGLES);
    ncglVertex3x(8 * NCGL_ONE, 8 * NCGL_ONE, 0);
    ncglVertex3x(56 * NCGL_ONE, 8 * NCGL_ONE, 0);
    ncglVertex3x(32 * NCGL_ONE, 56 * NCGL_ONE, 0);
    ncglEnd();

    if (!check_pixel(ncglReadPixel(32, 24), 0xFFFF4000u)) {
        novus_write("ncgl: pixel mismatch\n", 20);
        ncglDestroyContext(ctx);
        return 2;
    }
    if (ncglGetInfo(NCGL_INFO_TRIANGLES) != 1) {
        novus_write("ncgl: triangle count mismatch\n", 29);
        ncglDestroyContext(ctx);
        return 3;
    }
    novus_write("ncgl: triangle ok\n", 18);
    ncglDestroyContext(ctx);
    return 0;
}
