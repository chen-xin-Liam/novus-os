/**
 * Novus OS - link stubs for builds without the graphics stack.
 *
 * A server edition is compiled with `ENABLE_graphics=0 ENABLE_wm=0`: the
 * graphics/ and wm/ modules are not part of the image at all. A handful of
 * modules that stay in the build (the console, the panic path, the USB HID
 * driver, the devtab and so on) still mention `nd_*` and `nwm_*` symbols in
 * their error paths. Rather than wrap every one of those call sites in an
 * `#if`, this file provides no-op implementations that are only compiled
 * when the real thing is absent.
 *
 * Nothing here draws anything: `nd_screen()` and `nd_display()` return NULL,
 * which is exactly the "no framebuffer bound" state the console already
 * handles by falling back to COM1.
 */

#include "uefi.h"

#if !CONFIG_NOVUS_DISPLAY

#include "nd.h"
#include "nd_font_uni.h"
#include "nd_icon.h"
#include "nd_input.h"
#include "vga.h"
#include "nd_lang.h"
#include "nd_oemlogo.h"
#include "nd_ttf.h"

void nd_boot_spin_tick(void) {}
UINT32 nd_boot_spin_ticks(void) { return 0u; }
void nd_boot_splash_end(void) {}
void nd_boot_splash_mark_dirty(void) {}
void nd_boot_stage(UINT32 percent, const char *text) { (void)percent; (void)text; }
void nd_bsod(const char *code, const char *detail) { (void)code; (void)detail; }

nd_surface_t *nd_canvas(void) { return 0; }
nd_surface_t *nd_screen(void) { return 0; }
nd_surface_t *nd_splash_surface(void) { return 0; }
const nd_display_t *nd_display(void) { return 0; }
const nd_output_t *nd_outputs(UINT32 *count) {
  if (count != 0) {
    *count = 0u;
  }
  return 0;
}

/* Multi-monitor topology: a headless/server build has no outputs at all. */
void nd_mm_reset(void) {}
int nd_mm_add_output(UINT32 phys_w, UINT32 phys_h, int digital, int primary,
                     UINT32 cur_w, UINT32 cur_h, UINT32 refresh_mhz,
                     UINT32 pref_w, UINT32 pref_h, UINT32 pref_refresh_mhz) {
  (void)phys_w; (void)phys_h; (void)digital; (void)primary; (void)cur_w;
  (void)cur_h; (void)refresh_mhz; (void)pref_w; (void)pref_h;
  (void)pref_refresh_mhz;
  return -1;
}
int nd_mm_add_mode(UINT32 index, UINT32 w, UINT32 h, UINT32 refresh_mhz) {
  (void)index; (void)w; (void)h; (void)refresh_mhz;
  return -1;
}
UINT32 nd_mm_count(void) { return 0u; }
UINT32 nd_mm_topology(void) { return 0u; }
const nd_mm_output_t *nd_mm_output(UINT32 index) { (void)index; return 0; }
int nd_mm_enabled_count(void) { return 0; }
int nd_mm_any_enabled(void) { return 0; }
int nd_mm_primary_index(void) { return -1; }
int nd_mm_set_topology(UINT32 mode) { (void)mode; return -1; }
int nd_mm_enable(UINT32 index, int enabled) { (void)index; (void)enabled; return -1; }
int nd_mm_set_primary(UINT32 index) { (void)index; return -1; }
int nd_mm_set_resolution(UINT32 index, UINT32 w, UINT32 h, UINT32 refresh_mhz) {
  (void)index; (void)w; (void)h; (void)refresh_mhz;
  return -1;
}
int nd_mm_set_position(UINT32 index, INT32 x, INT32 y) {
  (void)index; (void)x; (void)y;
  return -1;
}
int nd_mm_place_relative(UINT32 index, UINT32 rel) {
  (void)index; (void)rel;
  return -1;
}
int nd_mm_auto_layout(void) { return -1; }
int nd_mm_canvas_size(UINT32 *width, UINT32 *height) {
  (void)width; (void)height;
  return -1;
}
int nd_mm_view(UINT32 index, INT32 *x, INT32 *y, UINT32 *w, UINT32 *h) {
  (void)index; (void)x; (void)y; (void)w; (void)h;
  return -1;
}
UINT32 nd_mm_frame_us(UINT32 index) { (void)index; return 0u; }
int nd_display_set_topology(UINT32 mode) { (void)mode; return -1; }
int nd_display_enable_output(UINT32 index, int enabled) {
  (void)index; (void)enabled;
  return -1;
}
int nd_display_set_primary(UINT32 index) { (void)index; return -1; }
int nd_display_set_resolution(UINT32 index, UINT32 w, UINT32 h,
                              UINT32 refresh_mhz) {
  (void)index; (void)w; (void)h; (void)refresh_mhz;
  return -1;
}
int nd_display_set_position(UINT32 index, INT32 x, INT32 y) {
  (void)index; (void)x; (void)y;
  return -1;
}
int nd_display_place_output(UINT32 index, UINT32 rel) {
  (void)index; (void)rel;
  return -1;
}
int nd_display_auto_layout(void) { return -1; }
int nd_display_reset_topology(void) { return -1; }

UINT32 nd_char_adv(UINT32 cp, UINT32 scale) { (void)cp; (void)scale; return 0u; }
UINT32 nd_text_width(const char *text, UINT32 scale) { (void)text; (void)scale; return 0u; }
UINT32 nd_text_width_n(const char *text, UINT32 bytes, UINT32 scale) {
  (void)text; (void)bytes; (void)scale;
  return 0u;
}

void nd_clear(nd_surface_t *s, nd_color_t c) { (void)s; (void)c; }
void nd_fill_rect(nd_surface_t *s, nd_rect_t r, nd_color_t c) { (void)s; (void)r; (void)c; }
void nd_frame(nd_surface_t *s, nd_rect_t r, INT32 thickness, nd_color_t c) {
  (void)s; (void)r; (void)thickness; (void)c;
}
void nd_hline(nd_surface_t *s, INT32 x0, INT32 x1, INT32 y, nd_color_t c) {
  (void)s; (void)x0; (void)x1; (void)y; (void)c;
}
void nd_gradient_v(nd_surface_t *s, nd_rect_t r, nd_color_t top, nd_color_t bottom) {
  (void)s; (void)r; (void)top; (void)bottom;
}
void nd_round_rect(nd_surface_t *s, nd_rect_t r, INT32 radius, nd_color_t c) {
  (void)s; (void)r; (void)radius; (void)c;
}
void nd_round_frame(nd_surface_t *s, nd_rect_t r, INT32 radius, INT32 thick,
                    nd_color_t c) {
  (void)s; (void)r; (void)radius; (void)thick; (void)c;
}
void nd_text(nd_surface_t *s, INT32 x, INT32 y, const char *text, nd_color_t c,
             UINT32 scale) {
  (void)s; (void)x; (void)y; (void)text; (void)c; (void)scale;
}
void nd_text_limit(nd_surface_t *s, INT32 x, INT32 y, const char *text,
                   UINT32 max_px, nd_color_t c, UINT32 scale) {
  (void)s; (void)x; (void)y; (void)text; (void)max_px; (void)c; (void)scale;
}
const UINT8 *nd_font_rows(UINT8 ch) { (void)ch; return 0; }
int nd_font_load_from(struct novusfs_fs *fs) { (void)fs; return -1; }
int nd_font_load_ttf(struct novusfs_fs *fs) { (void)fs; return -1; }
void nd_font_set_builtin_face(const UINT8 *data, UINT64 size) {
  (void)data; (void)size;
}
void nd_font_init_builtin(struct novusfs_fs *fs) { (void)fs; }
UINT32 nd_font_face_count(void) { return 0u; }
const char *nd_font_face_id(UINT32 index) { (void)index; return 0; }
const char *nd_font_face_label(UINT32 index) { (void)index; return 0; }
int nd_font_select(const char *id) { (void)id; return -1; }
int nd_font_select_index(UINT32 index) { (void)index; return -1; }
const char *nd_font_current_id(void) { return ""; }
const char *nd_font_current_label(void) { return ""; }
int nd_ttf_active(void) { return 0; }
const char *nd_ttf_family(void) { return ""; }

void nd_present(nd_rect_t r) { (void)r; }
void nd_present_invalidate(void) {}
int nd_wait_vsync(void) { return 0; }
void nd_crtc_blit(UINT32 index, const UINT32 *src, UINT32 src_stride,
                  INT32 x, INT32 y, UINT32 w, UINT32 h) {
  (void)index; (void)src; (void)src_stride; (void)x; (void)y; (void)w; (void)h;
}
void nd_cursor_hide(void) {}
void nd_cursor_set(INT32 x, INT32 y) { (void)x; (void)y; }
void nd_cursor_get(INT32 *x, INT32 *y) {
  if (x != 0) {
    *x = 0;
  }
  if (y != 0) {
    *y = 0;
  }
}

void nd_input_init(void) {}
void nd_input_poll(void) {}
int nd_input_pop(nd_event_t *out) { (void)out; return 0; }
void nd_input_mouse(INT32 *x, INT32 *y, UINT8 *buttons) {
  if (x != 0) {
    *x = 0;
  }
  if (y != 0) {
    *y = 0;
  }
  if (buttons != 0) {
    *buttons = 0u;
  }
}
void nd_input_feed_key(UINT8 src, UINT32 key, UINT8 mods) {
  (void)src;
#if CONFIG_NOVUS_SERVER
  /* Text-only edition: the USB HID boot keyboard has no widget layer to
   * deliver to, so feed its keys straight into the VGA text console. */
  vga_con_feed_key(key, mods);
#else
  (void)key; (void)mods;
#endif
}
void nd_input_feed_mouse_src(UINT8 src, INT32 dx, INT32 dy, UINT8 buttons,
                             int absolute) {
  (void)src; (void)dx; (void)dy; (void)buttons; (void)absolute;
}
void nd_input_feed_wheel(UINT8 src, INT32 notches) { (void)src; (void)notches; }
void nd_input_feed_wheel_mods(UINT8 src, INT32 notches, UINT8 mods) {
  (void)src; (void)notches; (void)mods;
}
void nd_input_feed_touch(UINT8 src, const nd_touch_contact_t *contacts, int n,
                         UINT8 buttons, UINT8 kind) {
  (void)src; (void)contacts; (void)n; (void)buttons; (void)kind;
}

void nd_lang_init(UINT32 lang) { (void)lang; }
void nd_icon_init(struct novusfs_fs *fs) { (void)fs; }

int nd_oem_logo_capture(void *system_table) { (void)system_table; return 0; }
INT32 nd_oem_logo_width(void) { return 0; }
INT32 nd_oem_logo_height(void) { return 0; }
const char *nd_oem_logo_reason(void) { return "no display stack in this build"; }

#endif /* !CONFIG_NOVUS_DISPLAY */

#if !CONFIG_NOVUS_WM

#include "nwm.h"

int nwm_activate_owner(UINT64 owner) { (void)owner; return -1; }
int nwm_owner_create(UINT64 owner, const char *title, INT32 x, INT32 y,
                     INT32 w, INT32 h, UINT32 *win) {
  (void)owner; (void)title; (void)x; (void)y; (void)w; (void)h; (void)win;
  return -1;
}
int nwm_owner_destroy(UINT64 owner, UINT32 win) { (void)owner; (void)win; return -1; }
int nwm_owner_clear(UINT64 owner, UINT32 win) { (void)owner; (void)win; return -1; }
int nwm_owner_flush(UINT64 owner, UINT32 win) { (void)owner; (void)win; return -1; }
int nwm_owner_title(UINT64 owner, UINT32 win, const char *title) {
  (void)owner; (void)win; (void)title;
  return -1;
}
int nwm_owner_shape(UINT64 owner, UINT32 win, UINT8 op, INT16 x, INT16 y,
                    INT16 w, INT16 h, UINT32 color) {
  (void)owner; (void)win; (void)op; (void)x; (void)y; (void)w; (void)h; (void)color;
  return -1;
}
int nwm_owner_text(UINT64 owner, UINT32 win, INT16 x, INT16 y, UINT8 scale,
                   const char *text, UINT32 len, UINT32 color) {
  (void)owner; (void)win; (void)x; (void)y; (void)scale; (void)text; (void)len;
  (void)color;
  return -1;
}
int nwm_owner_client(UINT32 win, INT32 *w, INT32 *h) { (void)win; (void)w; (void)h; return -1; }
int nwm_owner_rect(UINT32 win, INT32 *x, INT32 *y, INT32 *w, INT32 *h) {
  (void)win; (void)x; (void)y; (void)w; (void)h;
  return -1;
}
int nwm_owner_move(UINT64 owner, UINT32 win, INT32 x, INT32 y) {
  (void)owner; (void)win; (void)x; (void)y;
  return -1;
}
int nwm_owner_resize(UINT64 owner, UINT32 win, INT32 w, INT32 h) {
  (void)owner; (void)win; (void)w; (void)h;
  return -1;
}
int nwm_owner_focus(UINT64 owner, UINT32 win) { (void)owner; (void)win; return -1; }

#endif /* !CONFIG_NOVUS_WM */
