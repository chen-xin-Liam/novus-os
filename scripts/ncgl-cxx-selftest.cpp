// Host C++ regression for the NCOpenGL public headers: verifies that normal
// C++ code can include <ncgl/ncgl.hpp> and drive the CPU renderer with floats
// while the underlying ABI stays fixed-point.
#include <ncgl/ncgl.hpp>
#include <cstdio>

static int failures;
#define CHECK(cond) do { \
  if (!(cond)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } \
} while (0)

int main() {
    ncgl::Context ctx(48, 48);
    CHECK(ctx.valid());
    if (!ctx.valid()) return 1;
    CHECK(ctx.makeCurrent());

    ctx.viewport(0, 0, 48, 48);
    ctx.clearColor(0.0f, 0.0f, 0.0f, 1.0f);
    ctx.clear();

    ctx.matrixMode(NCGL_PROJECTION);
    ctx.loadIdentity();
    ctx.ortho(0.0f, 48.0f, 0.0f, 48.0f);
    ctx.matrixMode(NCGL_MODELVIEW);
    ctx.loadIdentity();

    ctx.enable(NCGL_DEPTH_TEST);
    ctx.depthFunc(NCGL_LESS);
    ctx.color(0, 200, 255, 255);
    ctx.begin(NCGL_TRIANGLES);
    ctx.vertex(4.0f, 4.0f);
    ctx.vertex(44.0f, 4.0f);
    ctx.vertex(24.0f, 44.0f);
    ctx.end();

    CHECK(ctx.readPixel(24, 20) == 0xFF00C8FFu);
    CHECK(ctx.readPixel(1, 1) == 0xFF000000u);
    CHECK(ctx.info(NCGL_INFO_TRIANGLES) == 1);
    CHECK(ctx.getError() == NCGL_NO_ERROR);

    // Second triangle behind the first must fail the depth test.
    ctx.color(255, 0, 0, 255);
    ctx.begin(NCGL_TRIANGLES);
    ctx.vertex(4.0f, 4.0f);
    ctx.vertex(44.0f, 4.0f);
    ctx.vertex(24.0f, 44.0f);
    ctx.end();
    CHECK(ctx.readPixel(24, 20) == 0xFF00C8FFu);

    // Matrix helpers and fixed-point conversion round trip.
    ctx.pushMatrix();
    ctx.translate(10.0f, 5.0f, 0.0f);
    ctx.scale(2.0f, 2.0f, 1.0f);
    ctx.rotate(90.0f, 0.0f, 0.0f, 1.0f);
    ctx.popMatrix();
    CHECK(ncgl::fixed_from_float(1.5f) == 98304);
    CHECK(ncgl::float_from_fixed(65536) == 1.0f);

    // Invalid viewport is reported through the C ABI error flag.
    ctx.viewport(40, 0, 20, 20);
    CHECK(ctx.getError() == NCGL_INVALID_VALUE);

    // Texture upload through the C++ wrapper.
    NcGLuint tex[1] = {0xFF112233u};
    ctx.bindTexture(1);
    ctx.texImage2D(1, 1, tex);
    CHECK(ctx.getError() == NCGL_NO_ERROR);
    ctx.bindTexture(0);

    std::printf("ncgl-cxx-selftest: %s\n", failures == 0 ? "PASS" : "FAIL");
    return failures == 0 ? 0 : 1;
}
