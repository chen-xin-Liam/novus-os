/**
 * Novus OS - shared shell shortcut predicates (KDE Plasma inspired).
 *
 * The predicates are pure functions of nd_event_t so the window manager and
 * the host regression suite share the exact same key/modifier rule.
 */

#ifndef NOVUS_ND_SHORTCUT_H
#define NOVUS_ND_SHORTCUT_H

#include "nd_input.h"

/* Alt+Space opens the KDE-style application launcher / command search.
 * Ctrl+Space belongs to the IME switch; Shift/Ctrl combinations must not
 * accidentally open the launcher. */
static inline int nd_is_launcher_shortcut(const nd_event_t *ev) {
  return ev != 0 && ev->type == ND_EV_KEY && ev->key == ' ' &&
         (ev->mods & ND_MOD_ALT) != 0u &&
         (ev->mods & (ND_MOD_CTRL | ND_MOD_SHIFT)) == 0u;
}

#endif /* NOVUS_ND_SHORTCUT_H */
