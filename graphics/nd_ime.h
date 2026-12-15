/**
 * Novus OS - pinyin input method (M9, Chinese support).
 *
 * Type Latin letters into a focused text box and a candidate window lists
 * the characters for that syllable; digits, space or Enter commit one.
 * The dictionary is generated (graphics/nd_ime_dict.c) and the glyphs come
 * from the same set the UI uses, so the IME cannot produce a character the
 * renderer has no shape for.
 *
 * Scope: single-syllable input. That is what fits in a kernel image and a
 * 16-entry composing buffer, and it covers the everyday case.
 */

#ifndef NOVUS_ND_IME_H
#define NOVUS_ND_IME_H

#include "uefi.h"
#include "nd.h"

#define ND_IME_CANDS 6

/* ---- generated dictionary (nd_ime_dict.c) ----------------------------- */

extern const UINT16 g_ime_count;
extern const UINT16 g_ime_off[];
extern const UINT16 g_ime_start[];
extern const UINT8  g_ime_len[];
extern const UINT32 g_ime_cand[];
extern const char   g_ime_pool[];

/* ---- runtime ---------------------------------------------------------- */

/* Reset state and log. Call once at boot, after the font is available. */
void nd_ime_init(void);

/* Offer a key to the IME. Returns 1 when the IME consumed it, 0 when the
 * text box should handle it (and the caller may then treat it as ASCII).
 * `edit` must be the focused text box. */
int nd_ime_key(void *edit, UINT32 key);

/* Same state machine without a widget: used by the window manager, which
 * forwards the committed codepoint to the focused client as a key event.
 * Returns 1 when consumed; *commit is 0 unless this key completed a
 * composition. */
int nd_ime_key_ex(UINT32 key, UINT32 *commit);

/* Draw the candidate window if composing. Called by ng_render() so it is
 * composited above everything else in the damage area. */
void nd_ime_draw(nd_surface_t *s);

/* Draw the candidate window at a caller-chosen position (top-left of the
 * popup). The WM uses this for client windows, which have no widget caret. */
void nd_ime_draw_at(nd_surface_t *s, INT32 x, INT32 y);

/* True while composing, and the area the popup occupied last time (for
 * damage bookkeeping). */
int  nd_ime_active(void);
void nd_ime_bounds(INT32 *x, INT32 *y, INT32 *w, INT32 *h);

/* End an open composition and repaint the pixels the popup occupies, even
 * when the widget that owned the caret is about to disappear. ng_show()
 * hiding a card and a focus move both call this: the popup is painted
 * outside its widget, and nd_ime_draw() bails out once the caret is gone,
 * so without this the candidate window stayed on screen after the card
 * closed. */
void nd_ime_cancel(void);

/* Chinese/Latin input mode. With the IME in Latin mode (en=1) every
 * printable key is passed straight to the text box, so typing English
 * does not start a pinyin composition. Default is Chinese (en=0). */
void nd_ime_set_en(int en);
int  nd_ime_en(void);

#endif /* NOVUS_ND_IME_H */
