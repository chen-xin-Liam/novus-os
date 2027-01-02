#include <stdio.h>
#include "../graphics/nd_multimon.h"

static int checks;
static int failures;

#define CHECK(c) do { \
  checks++; \
  if (!(c)) { \
    printf("FAIL line %d: %s\n", __LINE__, #c); \
    failures++; \
  } \
} while (0)

int main(void) {
  UINT32 w, h;
  INT32 x, y;
  UINT32 vw, vh;
  UINT32 i;

  nd_mm_reset();
  CHECK(nd_mm_count() == 0u);
  CHECK(nd_mm_canvas_size(&w, &h) == -1);
  CHECK(nd_mm_primary_index() == -1);
  CHECK(nd_mm_view(0, &x, &y, &vw, &vh) == -1);

  /* Primary only; modes carry EDID refresh rates in millihertz. */
  CHECK(nd_mm_add_output(1920, 1080, 1, 0, 1920, 1080, 60000,
                         1920, 1080, 60000) == 0);
  CHECK(nd_mm_add_mode(0, 1280, 720, 60000) == 0);
  CHECK(nd_mm_add_mode(0, 1280, 720, 59940) == 0);
  CHECK(nd_mm_add_mode(0, 1024, 768, 75000) == 0);
  CHECK(nd_mm_add_mode(0, 1920, 1080, 60000) == 0);   /* duplicate */
  CHECK(nd_mm_add_mode(0, 1280, 720, 60000) == 0);
  CHECK(nd_mm_output(0)->mode_count == 4u);
  CHECK(nd_mm_add_mode(0, 100, 100, 60000) == -1);
  CHECK(nd_mm_add_mode(0, 1920, 1080, 99999999u) == -1);
  CHECK(nd_mm_add_mode(0, 800, 600, 60000) == 0);
  CHECK(nd_mm_add_mode(0, 800, 600, 56000) == 0);
  CHECK(nd_mm_add_mode(0, 800, 600, 75000) == 0);
  CHECK(nd_mm_add_mode(0, 800, 600, 72000) == 0);
  CHECK(nd_mm_add_mode(0, 800, 600, 85000) == 0);
  CHECK(nd_mm_add_mode(0, 800, 600, 48000) == 0);
  CHECK(nd_mm_add_mode(0, 800, 600, 64000) == 0);
  CHECK(nd_mm_add_mode(0, 800, 600, 50000) == 0);
  CHECK(nd_mm_output(0)->mode_count == ND_MM_MAX_MODES);
  CHECK(nd_mm_add_mode(0, 1600, 900, 60000) == -1);   /* table full */

  CHECK(nd_mm_count() == 1u);
  CHECK(nd_mm_output(0)->primary != 0u);
  CHECK(nd_mm_output(0)->enabled != 0u);
  CHECK(nd_mm_primary_index() == 0);
  CHECK(nd_mm_topology() == ND_MM_MODE_CLONE);
  CHECK(nd_mm_canvas_size(&w, &h) == 0 && w == 1920u && h == 1080u);
  CHECK(nd_mm_view(0, &x, &y, &vw, &vh) == 0 &&
        x == 0 && y == 0 && vw == 1920u && vh == 1080u);
  CHECK(nd_mm_frame_us(0) == 16667u);

  /* Second monitor starts disabled so default single-head boot behaviour and
   * the HP secondary-framebuffer safety remain intact. */
  CHECK(nd_mm_add_output(2560, 1440, 1, 0, 2560, 1440, 0,
                         2560, 1440, 60000) == 1);
  CHECK(nd_mm_add_mode(1, 1920, 1080, 60000) == 0);
  CHECK(nd_mm_add_mode(1, 1280, 720, 59940) == 0);
  CHECK(nd_mm_output(1)->enabled == 0u);
  CHECK(nd_mm_enabled_count() == 1);
  CHECK(nd_mm_view(1, &x, &y, &vw, &vh) == -1);
  CHECK(nd_mm_canvas_size(&w, &h) == 0 && w == 1920u && h == 1080u);

  /* Enabling places it to the right. Clone still maps the whole canvas to
   * every output; extending turns that into per-output viewports. */
  CHECK(nd_mm_enable(1, 1) == 0);
  CHECK(nd_mm_enabled_count() == 2);
  CHECK(nd_mm_output(1)->enabled != 0u);
  CHECK(nd_mm_output(1)->x == 1920);
  CHECK(nd_mm_output(1)->y == 0);
  CHECK(nd_mm_canvas_size(&w, &h) == 0 && w == 1920u && h == 1080u);
  CHECK(nd_mm_view(1, &x, &y, &vw, &vh) == 0 &&
        x == 0 && y == 0 && vw == 1920u && vh == 1080u);

  CHECK(nd_mm_set_topology(ND_MM_MODE_EXTEND) == 0);
  CHECK(nd_mm_topology() == ND_MM_MODE_EXTEND);
  CHECK(nd_mm_canvas_size(&w, &h) == 0 && w == 4480u && h == 1440u);
  CHECK(nd_mm_view(0, &x, &y, &vw, &vh) == 0 &&
        x == 0 && y == 0 && vw == 1920u && vh == 1080u);
  CHECK(nd_mm_view(1, &x, &y, &vw, &vh) == 0 &&
        x == 1920 && y == 0 && vw == 2560u && vh == 1440u);

  /* Relative layout: left of primary shifts to canonical origin (0,0) and
   * primary moves right so the canvas never has a negative origin. */
  CHECK(nd_mm_place_relative(1, ND_MM_REL_LEFT) == 0);
  CHECK(nd_mm_output(1)->x == 0 && nd_mm_output(1)->y == 0);
  CHECK(nd_mm_output(0)->x == 2560 && nd_mm_output(0)->y == 0);
  CHECK(nd_mm_canvas_size(&w, &h) == 0 && w == 4480u && h == 1440u);
  CHECK(nd_mm_view(1, &x, &y, &vw, &vh) == 0 &&
        x == 0 && y == 0 && vw == 2560u && vh == 1440u);
  CHECK(nd_mm_view(0, &x, &y, &vw, &vh) == 0 &&
        x == 2560 && y == 0 && vw == 1920u && vh == 1080u);

  CHECK(nd_mm_place_relative(1, ND_MM_REL_BELOW) == 0);
  CHECK(nd_mm_output(0)->x == 0 && nd_mm_output(0)->y == 0);
  CHECK(nd_mm_output(1)->x == 0 && nd_mm_output(1)->y == 1080);
  CHECK(nd_mm_canvas_size(&w, &h) == 0 && w == 2560u && h == 2520u);
  CHECK(nd_mm_view(1, &x, &y, &vw, &vh) == 0 &&
        x == 0 && y == 1080 && vw == 2560u && vh == 1440u);

  /* Overlapping free position is rejected; a non-overlapping absolute
   * position is normalised. */
  CHECK(nd_mm_set_position(1, 0, 0) == -1);
  CHECK(nd_mm_set_position(1, 1920, 0) == 0);
  CHECK(nd_mm_output(0)->x == 0 && nd_mm_output(0)->y == 0);
  CHECK(nd_mm_output(1)->x == 1920 && nd_mm_output(1)->y == 0);
  CHECK(nd_mm_set_position(1, -2000, 0) == -1);   /* overlaps primary at -2000..560 */

  /* Placement above/below and relative to a non-zero primary. */
  CHECK(nd_mm_place_relative(1, ND_MM_REL_ABOVE) == 0);
  CHECK(nd_mm_output(0)->x == 0 && nd_mm_output(0)->y == 1440);
  CHECK(nd_mm_output(1)->x == 0 && nd_mm_output(1)->y == 0);
  CHECK(nd_mm_canvas_size(&w, &h) == 0 && w == 2560u && h == 2520u);

  /* Resolution selection: matching w/h with explicit refresh, 0 picks the
   * highest advertised refresh, unknown modes are refused. */
  CHECK(nd_mm_set_resolution(1, 1920, 1080, 60000) == 0);
  CHECK(nd_mm_output(1)->width == 1920u && nd_mm_output(1)->height == 1080u);
  CHECK(nd_mm_output(1)->refresh_mhz == 60000u);
  CHECK(nd_mm_set_resolution(1, 1280, 720, 0) == 0);
  CHECK(nd_mm_output(1)->width == 1280u);
  CHECK(nd_mm_output(1)->refresh_mhz == 59940u);
  CHECK(nd_mm_set_resolution(1, 1280, 720, 12345) == -1);
  CHECK(nd_mm_set_resolution(1, 1366, 768, 0) == -1);
  CHECK(nd_mm_set_resolution(1, 1920, 1080, 0) == 0);
  CHECK(nd_mm_output(1)->width == 1920u);
  CHECK(nd_mm_set_resolution(0, 800, 600, 0) == 0);
  CHECK(nd_mm_output(0)->refresh_mhz == 85000u);   /* highest 800x600 mode */
  CHECK(nd_mm_frame_us(0) == 11765u);
  CHECK(nd_mm_frame_us(1) == 16667u);
  CHECK(nd_mm_frame_us(99) == 0u);

  /* Changing the primary resolution shrinks/overlap-resolves extension. */
  CHECK(nd_mm_set_resolution(0, 1280, 720, 60000) == 0);
  CHECK(nd_mm_output(0)->width == 1280u && nd_mm_output(0)->height == 720u);
  CHECK(nd_mm_output(1)->y == 0);
  /* After normalisation bounds include both output sizes. */
  CHECK(nd_mm_canvas_size(&w, &h) == 0 && w == 1920u && h == 2160u);

  /* Auto layout puts primary at (0,0) and others to its right. */
  CHECK(nd_mm_auto_layout() == 0);
  CHECK(nd_mm_output(0)->x == 0 && nd_mm_output(0)->y == 0);
  CHECK(nd_mm_output(1)->x == 1280 && nd_mm_output(1)->y == 0);
  CHECK(nd_mm_canvas_size(&w, &h) == 0 && w == 3200u && h == 1080u);
  CHECK(nd_mm_view(1, &x, &y, &vw, &vh) == 0 &&
        x == 1280 && y == 0 && vw == 1920u && vh == 1080u);

  /* Third output, disable and re-enable. */
  CHECK(nd_mm_add_output(1024, 768, 0, 0, 1024, 768, 60000,
                         1024, 768, 60000) == 2);
  CHECK(nd_mm_add_mode(2, 800, 600, 75000) == 0);
  CHECK(nd_mm_enable(2, 1) == 0);
  CHECK(nd_mm_enabled_count() == 3);
  CHECK(nd_mm_output(2)->x == 3200 && nd_mm_output(2)->y == 0);
  CHECK(nd_mm_canvas_size(&w, &h) == 0 && w == 4224u && h == 1080u);
  CHECK(nd_mm_enable(1, 0) == 0);
  CHECK(nd_mm_enabled_count() == 2);
  CHECK(nd_mm_output(1)->enabled == 0u);
  CHECK(nd_mm_view(1, &x, &y, &vw, &vh) == -1);
  CHECK(nd_mm_canvas_size(&w, &h) == 0 && w == 4224u && h == 768u);
  CHECK(nd_mm_enable(2, 0) == 0);
  CHECK(nd_mm_enabled_count() == 1);
  CHECK(nd_mm_enable(0, 0) == -1);          /* primary cannot be disabled */
  CHECK(nd_mm_enable(2, 0) == 0);           /* already off */
  CHECK(nd_mm_set_position(1, 0, 0) == -1); /* disabled cannot be placed */

  /* Primary switch changes clone canvas and keeps the old head alive. */
  CHECK(nd_mm_enable(1, 1) == 0);
  CHECK(nd_mm_set_topology(ND_MM_MODE_CLONE) == 0);
  CHECK(nd_mm_set_primary(1) == 0);
  CHECK(nd_mm_primary_index() == 1);
  CHECK(nd_mm_output(1)->primary != 0u);
  CHECK(nd_mm_output(0)->primary == 0u);
  CHECK(nd_mm_output(0)->enabled != 0u);
  CHECK(nd_mm_canvas_size(&w, &h) == 0 && w == 1920u && h == 1080u);
  CHECK(nd_mm_view(0, &x, &y, &vw, &vh) == 0 &&
        x == 0 && y == 0 && vw == 1920u && vh == 1080u);

  /* Primary switch to a disabled output enables it. */
  CHECK(nd_mm_set_primary(2) == 0);
  CHECK(nd_mm_output(2)->enabled != 0u);
  CHECK(nd_mm_output(2)->primary != 0u);
  CHECK(nd_mm_primary_index() == 2);
  CHECK(nd_mm_canvas_size(&w, &h) == 0 && w == 1024u && h == 768u);
  CHECK(nd_mm_set_primary(3) == -1);
  CHECK(nd_mm_set_topology(9) == -1);
  CHECK(nd_mm_add_output(100, 100, 1, 0, 100, 100, 60000, 0, 0, 0) == -1);
  CHECK(nd_mm_count() == 3u);

  /* Extend with three outputs resolves overlaps after a resolution growth. */
  CHECK(nd_mm_set_primary(0) == 0);
  CHECK(nd_mm_enable(1, 1) == 0);
  CHECK(nd_mm_enable(2, 1) == 0);
  CHECK(nd_mm_set_topology(ND_MM_MODE_EXTEND) == 0);
  CHECK(nd_mm_auto_layout() == 0);
  CHECK(nd_mm_canvas_size(&w, &h) == 0 && w == 4224u && h == 1080u);
  CHECK(nd_mm_set_resolution(0, 1920, 1080, 0) == 0);
  CHECK(nd_mm_canvas_size(&w, &h) == 0);
  for (i = 0u; i < 3u; i++) {
    const nd_mm_output_t *a = nd_mm_output(i);
    UINT32 j;

    CHECK(a != NULL && a->enabled != 0u);
    for (j = i + 1u; j < 3u; j++) {
      const nd_mm_output_t *b = nd_mm_output(j);

      CHECK(!(a->x < b->x + (INT32)b->width &&
              b->x < a->x + (INT32)a->width &&
              a->y < b->y + (INT32)b->height &&
              b->y < a->y + (INT32)a->height));
    }
  }
  CHECK(nd_mm_view(0, &x, &y, &vw, &vh) == 0 && x == 0);

  printf("[MULTIMON-TEST] %d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
