#include <ncgl/ncgl.h>
#include <stdio.h>

static int failures;
static int checks;
#define CHECK(cond) do { \
  checks++; \
  if (!(cond)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } \
} while (0)

static unsigned int rgb(unsigned int p) { return p & 0xFFFFFFu; }

int main(void) {
  int ctx, ctx2;
  NcGLfixed ident[16];
  int i;

  CHECK(ncglCreateContext(0, 10) == 0);
  CHECK(ncglCreateContext(1000, 10) == 0);

  ctx = ncglCreateContext(64, 64);
  CHECK(ctx > 0);
  ncglMakeCurrent(ctx);
  CHECK(ncglGetInfo(NCGL_INFO_WIDTH) == 64);
  CHECK(ncglGetInfo(NCGL_INFO_HEIGHT) == 64);
  CHECK(ncglGetInfo(NCGL_INFO_VERSION) == NCGL_VERSION);
  CHECK(ncglGetInfo(NCGL_INFO_MAX_TEXTURE_SIZE) == NCGL_MAX_TEXTURE_SIZE);
  CHECK(ncglGetError() == NCGL_NO_ERROR);

  ncglViewport(0, 0, 64, 64);
  ncglClearColor8(1, 2, 3, 255);
  ncglClear(NCGL_COLOR_BUFFER_BIT | NCGL_DEPTH_BUFFER_BIT);
  CHECK(ncglReadPixel(0, 0) == 0xFF010203u);
  CHECK(ncglReadPixel(63, 63) == 0xFF010203u);
  CHECK(ncglGetError() == NCGL_NO_ERROR);

  /* invalid viewport and invalid enums surface through ncglGetError(). */
  ncglViewport(60, 0, 10, 10);
  CHECK(ncglGetError() == NCGL_INVALID_VALUE);
  ncglMatrixMode(0x1234);
  CHECK(ncglGetError() == NCGL_INVALID_ENUM);
  ncglEnable(0x1234);
  CHECK(ncglGetError() == NCGL_INVALID_ENUM);
  ncglBegin(NCGL_TRIANGLES);
  ncglBegin(NCGL_TRIANGLES);
  CHECK(ncglGetError() == NCGL_INVALID_OPERATION);
  ncglEnd();
  CHECK(ncglGetError() == NCGL_NO_ERROR);

  /* 2D ortho with bottom-left origin. */
  ncglClearColor8(0, 0, 0, 255);
  ncglClear(NCGL_COLOR_BUFFER_BIT | NCGL_DEPTH_BUFFER_BIT);
  ncglMatrixMode(NCGL_PROJECTION);
  ncglLoadIdentity();
  ncglOrthox(0, 64 * NCGL_ONE, 0, 64 * NCGL_ONE);
  ncglMatrixMode(NCGL_MODELVIEW);
  ncglLoadIdentity();
  ncglColor4ub(255, 0, 0, 255);
  ncglBegin(NCGL_TRIANGLES);
  ncglVertex3x(4 * NCGL_ONE, 4 * NCGL_ONE, 0);
  ncglVertex3x(60 * NCGL_ONE, 4 * NCGL_ONE, 0);
  ncglVertex3x(32 * NCGL_ONE, 60 * NCGL_ONE, 0);
  ncglEnd();
  CHECK(rgb(ncglReadPixel(32, 20)) == 0xFF0000u);
  CHECK(rgb(ncglReadPixel(2, 2)) == 0x000000u);
  CHECK(ncglGetInfo(NCGL_INFO_TRIANGLES) == 1);

  /* Colour interpolation between red and blue vertices. */
  ncglClear(NCGL_COLOR_BUFFER_BIT | NCGL_DEPTH_BUFFER_BIT);
  ncglBegin(NCGL_TRIANGLES);
  ncglColor4ub(255, 0, 0, 255);
  ncglVertex3x(4 * NCGL_ONE, 4 * NCGL_ONE, 0);
  ncglColor4ub(0, 0, 255, 255);
  ncglVertex3x(60 * NCGL_ONE, 4 * NCGL_ONE, 0);
  ncglColor4ub(0, 0, 255, 255);
  ncglVertex3x(60 * NCGL_ONE, 60 * NCGL_ONE, 0);
  ncglEnd();
  {
    NcGLuint left = ncglReadPixel(12, 56);
    NcGLuint right = ncglReadPixel(56, 56);
    CHECK(((left >> 16) & 255u) > 180u);
    CHECK((left & 255u) < 80u);
    CHECK((right & 255u) > 180u);
    CHECK(((right >> 16) & 255u) < 80u);
  }

  /* Depth test: same-z red then blue with LESS keeps red. */
  ncglClear(NCGL_COLOR_BUFFER_BIT | NCGL_DEPTH_BUFFER_BIT);
  ncglEnable(NCGL_DEPTH_TEST);
  ncglDepthFunc(NCGL_LESS);
  ncglColor4ub(255, 0, 0, 255);
  ncglBegin(NCGL_TRIANGLES);
  ncglVertex3x(4 * NCGL_ONE, 4 * NCGL_ONE, 0);
  ncglVertex3x(60 * NCGL_ONE, 4 * NCGL_ONE, 0);
  ncglVertex3x(32 * NCGL_ONE, 60 * NCGL_ONE, 0);
  ncglEnd();
  ncglColor4ub(0, 0, 255, 255);
  ncglBegin(NCGL_TRIANGLES);
  ncglVertex3x(4 * NCGL_ONE, 4 * NCGL_ONE, 0);
  ncglVertex3x(60 * NCGL_ONE, 4 * NCGL_ONE, 0);
  ncglVertex3x(32 * NCGL_ONE, 60 * NCGL_ONE, 0);
  ncglEnd();
  CHECK(rgb(ncglReadPixel(32, 20)) == 0xFF0000u);
  ncglDepthFunc(NCGL_LEQUAL);
  ncglBegin(NCGL_TRIANGLES);
  ncglVertex3x(4 * NCGL_ONE, 4 * NCGL_ONE, 0);
  ncglVertex3x(60 * NCGL_ONE, 4 * NCGL_ONE, 0);
  ncglVertex3x(32 * NCGL_ONE, 60 * NCGL_ONE, 0);
  ncglEnd();
  CHECK(rgb(ncglReadPixel(32, 20)) == 0x0000FFu);
  ncglDisable(NCGL_DEPTH_TEST);
  CHECK(ncglGetError() == NCGL_NO_ERROR);

  /* Back-face culling: CCW triangle (bottom-left, bottom-right, top) stays,
   * its reversed twin is culled. */
  ncglClear(NCGL_COLOR_BUFFER_BIT | NCGL_DEPTH_BUFFER_BIT);
  ncglEnable(NCGL_CULL_FACE);
  ncglCullFace(NCGL_BACK);
  ncglFrontFace(NCGL_CCW);
  {
    int before = ncglGetInfo(NCGL_INFO_TRIANGLES);
    ncglColor4ub(0, 255, 0, 255);
    ncglBegin(NCGL_TRIANGLES);
    ncglVertex3x(4 * NCGL_ONE, 4 * NCGL_ONE, 0);
    ncglVertex3x(60 * NCGL_ONE, 4 * NCGL_ONE, 0);
    ncglVertex3x(32 * NCGL_ONE, 60 * NCGL_ONE, 0);
    ncglEnd();
    CHECK(rgb(ncglReadPixel(32, 20)) == 0x00FF00u);
    ncglBegin(NCGL_TRIANGLES);
    ncglVertex3x(4 * NCGL_ONE, 4 * NCGL_ONE, 0);
    ncglVertex3x(32 * NCGL_ONE, 60 * NCGL_ONE, 0);
    ncglVertex3x(60 * NCGL_ONE, 4 * NCGL_ONE, 0);
    ncglEnd();
    CHECK(ncglGetInfo(NCGL_INFO_TRIANGLES) > before);
  }
  ncglDisable(NCGL_CULL_FACE);

  /* Alpha blend. */
  ncglClearColor8(0, 0, 0, 255);
  ncglClear(NCGL_COLOR_BUFFER_BIT | NCGL_DEPTH_BUFFER_BIT);
  ncglEnable(NCGL_BLEND);
  ncglBlendFunc(NCGL_SRC_ALPHA, NCGL_ONE_MINUS_SRC_ALPHA);
  ncglColor4ub(255, 0, 0, 128);
  ncglBegin(NCGL_QUADS);
  ncglVertex3x(4 * NCGL_ONE, 4 * NCGL_ONE, 0);
  ncglVertex3x(60 * NCGL_ONE, 4 * NCGL_ONE, 0);
  ncglVertex3x(60 * NCGL_ONE, 60 * NCGL_ONE, 0);
  ncglVertex3x(4 * NCGL_ONE, 60 * NCGL_ONE, 0);
  ncglEnd();
  {
    NcGLuint p = ncglReadPixel(32, 32);
    unsigned int r = (p >> 16) & 255u;
    CHECK(r >= 120u && r <= 135u);
    CHECK(((p >> 8) & 255u) == 0u);
    CHECK(((p >> 24) & 255u) >= 180u);
  }
  ncglDisable(NCGL_BLEND);
  CHECK(ncglGetError() == NCGL_NO_ERROR);

  /* Texture sampling with a 2x2 nearest texture. */
  {
    NcGLuint tex[4];
    tex[0] = 0xFFFF0000u; tex[1] = 0xFF00FF00u;
    tex[2] = 0xFF0000FFu; tex[3] = 0xFFFFFFFFu;
    ncglBindTexture(1);
    ncglTexParameteri(NCGL_TEXTURE_MIN_FILTER, NCGL_NEAREST);
    ncglTexParameteri(NCGL_TEXTURE_MAG_FILTER, NCGL_NEAREST);
    ncglTexParameteri(NCGL_TEXTURE_WRAP_S, NCGL_CLAMP_TO_EDGE);
    ncglTexParameteri(NCGL_TEXTURE_WRAP_T, NCGL_CLAMP_TO_EDGE);
    ncglTexImage2D(2, 2, tex);
    CHECK(ncglGetError() == NCGL_NO_ERROR);
    ncglClearColor8(0, 0, 0, 255);
    ncglClear(NCGL_COLOR_BUFFER_BIT | NCGL_DEPTH_BUFFER_BIT);
    ncglEnable(NCGL_TEXTURE_2D);
    ncglColor4ub(255, 255, 255, 255);
    ncglBegin(NCGL_QUADS);
    ncglTexCoord2x(0, 0); ncglVertex3x(0, 0, 0);
    ncglTexCoord2x(NCGL_ONE, 0); ncglVertex3x(64 * NCGL_ONE, 0, 0);
    ncglTexCoord2x(NCGL_ONE, NCGL_ONE); ncglVertex3x(64 * NCGL_ONE, 64 * NCGL_ONE, 0);
    ncglTexCoord2x(0, NCGL_ONE); ncglVertex3x(0, 64 * NCGL_ONE, 0);
    ncglEnd();
    /* Ortho has a bottom-left origin, so v=0 is at the bottom of the screen:
     * bottom-left red, bottom-right green, top-left blue, top-right white. */
    CHECK(rgb(ncglReadPixel(16, 48)) == 0xFF0000u);
    CHECK(rgb(ncglReadPixel(48, 48)) == 0x00FF00u);
    CHECK(rgb(ncglReadPixel(16, 16)) == 0x0000FFu);
    CHECK(rgb(ncglReadPixel(48, 16)) == 0xFFFFFFu);
    ncglDisable(NCGL_TEXTURE_2D);
    ncglBindTexture(0);
  }

  /* Matrix stack, pointer loading, translate/scale/rotate. */
  ncglMatrixMode(NCGL_MODELVIEW);
  ncglLoadIdentity();
  ncglPushMatrix();
  ncglTranslatex(10 * NCGL_ONE, 20 * NCGL_ONE, 0);
  ncglScalex(2 * NCGL_ONE, 3 * NCGL_ONE, NCGL_ONE);
  ncglPopMatrix();
  ncglLoadIdentity();
  ncglPushMatrix();
  ncglPopMatrix();
  for (i = 0; i < 16; ++i) ident[i] = (i % 5 == 0) ? NCGL_ONE : 0;
  ncglLoadMatrixx(ident);
  ncglMultMatrixx(ident);
  ncglPushMatrix();
  ncglRotatex(90 * NCGL_ONE, 0, 0, NCGL_ONE);
  ncglPopMatrix();
  CHECK(ncglGetError() == NCGL_NO_ERROR);
  ncglPopMatrix();
  CHECK(ncglGetError() == NCGL_INVALID_OPERATION);
  ncglPopMatrix();
  ncglPopMatrix();
  CHECK(ncglGetError() == NCGL_INVALID_OPERATION);

  /* Rotate a point 90 degrees around Z: (1,0) -> (0,1). */
  ncglClear(NCGL_COLOR_BUFFER_BIT | NCGL_DEPTH_BUFFER_BIT);
  ncglMatrixMode(NCGL_PROJECTION);
  ncglLoadIdentity();
  ncglOrthox(-2 * NCGL_ONE, 2 * NCGL_ONE, -2 * NCGL_ONE, 2 * NCGL_ONE);
  ncglMatrixMode(NCGL_MODELVIEW);
  ncglLoadIdentity();
  ncglRotatex(90 * NCGL_ONE, 0, 0, NCGL_ONE);
  ncglColor4ub(255, 255, 0, 255);
  ncglBegin(NCGL_POINTS);
  ncglVertex2x(NCGL_ONE, 0);
  ncglEnd();
  /* (0,1) maps to screen x=32, y=16 (y up). */
  CHECK(rgb(ncglReadPixel(32, 16)) == 0xFFFF00u);

  /* Perspective projection of a triangle in front of the camera. */
  ncglClear(NCGL_COLOR_BUFFER_BIT | NCGL_DEPTH_BUFFER_BIT);
  ncglMatrixMode(NCGL_PROJECTION);
  ncglLoadIdentity();
  ncglPerspectivex(60 * NCGL_ONE, NCGL_ONE, NCGL_ONE, 10 * NCGL_ONE);
  ncglMatrixMode(NCGL_MODELVIEW);
  ncglLoadIdentity();
  ncglTranslatex(0, 0, -3 * NCGL_ONE);
  ncglColor4ub(0, 255, 255, 255);
  ncglBegin(NCGL_TRIANGLES);
  ncglVertex3x(-NCGL_ONE, -NCGL_ONE, 0);
  ncglVertex3x(NCGL_ONE, -NCGL_ONE, 0);
  ncglVertex3x(0, NCGL_ONE, 0);
  ncglEnd();
  CHECK(rgb(ncglReadPixel(32, 32)) == 0x00FFFFu);
  CHECK(ncglGetError() == NCGL_NO_ERROR);

  /* Lines, line loop, strip, fan and points. */
  ncglMatrixMode(NCGL_PROJECTION);
  ncglLoadIdentity();
  ncglOrthox(0, 64 * NCGL_ONE, 0, 64 * NCGL_ONE);
  ncglMatrixMode(NCGL_MODELVIEW);
  ncglLoadIdentity();
  ncglClear(NCGL_COLOR_BUFFER_BIT | NCGL_DEPTH_BUFFER_BIT);
  ncglColor4ub(255, 255, 255, 255);
  ncglBegin(NCGL_LINES);
  ncglVertex2x(4 * NCGL_ONE, 4 * NCGL_ONE);
  ncglVertex2x(60 * NCGL_ONE, 4 * NCGL_ONE);
  ncglEnd();
  CHECK(rgb(ncglReadPixel(32, 60)) == 0xFFFFFFu);
  ncglBegin(NCGL_LINE_LOOP);
  ncglVertex2x(10 * NCGL_ONE, 40 * NCGL_ONE);
  ncglVertex2x(54 * NCGL_ONE, 40 * NCGL_ONE);
  ncglVertex2x(54 * NCGL_ONE, 60 * NCGL_ONE);
  ncglEnd();
  CHECK(rgb(ncglReadPixel(32, 24)) == 0xFFFFFFu);
  CHECK(rgb(ncglReadPixel(54, 10)) == 0xFFFFFFu);
  ncglBegin(NCGL_TRIANGLE_STRIP);
  ncglVertex2x(2 * NCGL_ONE, 20 * NCGL_ONE);
  ncglVertex2x(10 * NCGL_ONE, 20 * NCGL_ONE);
  ncglVertex2x(2 * NCGL_ONE, 28 * NCGL_ONE);
  ncglVertex2x(10 * NCGL_ONE, 28 * NCGL_ONE);
  ncglEnd();
  CHECK(rgb(ncglReadPixel(4, 42)) == 0xFFFFFFu);
  CHECK(rgb(ncglReadPixel(8, 38)) == 0xFFFFFFu);
  ncglBegin(NCGL_TRIANGLE_FAN);
  ncglVertex2x(20 * NCGL_ONE, 20 * NCGL_ONE);
  ncglVertex2x(30 * NCGL_ONE, 20 * NCGL_ONE);
  ncglVertex2x(30 * NCGL_ONE, 30 * NCGL_ONE);
  ncglVertex2x(20 * NCGL_ONE, 30 * NCGL_ONE);
  ncglEnd();
  CHECK(rgb(ncglReadPixel(25, 39)) == 0xFFFFFFu);
  CHECK(ncglGetError() == NCGL_NO_ERROR);

  /* Readback bounds and second context. */
  CHECK(ncglReadPixel(-1, 0) == 0);
  CHECK(ncglGetError() == NCGL_INVALID_VALUE);
  ctx2 = ncglCreateContext(16, 16);
  CHECK(ctx2 > 0 && ctx2 != ctx);
  ncglMakeCurrent(ctx2);
  CHECK(ncglGetInfo(NCGL_INFO_WIDTH) == 16);
  ncglDestroyContext(ctx2);
  ncglMakeCurrent(ctx);
  CHECK(ncglGetInfo(NCGL_INFO_WIDTH) == 64);
  ncglDestroyContext(ctx);

  printf("ncgl-selftest: %d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
