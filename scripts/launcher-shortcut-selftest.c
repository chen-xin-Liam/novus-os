/**
 * Host regression for the KDE-inspired Alt+Space launcher shortcut.
 *
 * The predicate is shared with wm/novus-wm/nwm.c via graphics/nd_shortcut.h,
 * so this test checks the exact key/modifier decision the WM uses.
 */
#include <stdio.h>
#include "nd_shortcut.h"

#define CHECK(cond)                                                   \
  do {                                                                \
    if (!(cond)) {                                                    \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
      return 1;                                                       \
    }                                                                 \
  } while (0)

static nd_event_t key_ev(UINT32 key, UINT8 mods) {
  nd_event_t ev = {0};
  ev.type       = ND_EV_KEY;
  ev.key        = key;
  ev.mods       = mods;
  return ev;
}

int main(void) {
  nd_event_t ev;

  CHECK(nd_is_launcher_shortcut(0) == 0);

  ev = key_ev(' ', ND_MOD_ALT);
  CHECK(nd_is_launcher_shortcut(&ev) == 1);

  ev = key_ev(' ', ND_MOD_ALT | ND_MOD_SHIFT);
  CHECK(nd_is_launcher_shortcut(&ev) == 0);

  ev = key_ev(' ', ND_MOD_ALT | ND_MOD_CTRL);
  CHECK(nd_is_launcher_shortcut(&ev) == 0);

  ev = key_ev(' ', ND_MOD_CTRL); /* IME switch, not launcher */
  CHECK(nd_is_launcher_shortcut(&ev) == 0);

  ev = key_ev(' ', 0u);
  CHECK(nd_is_launcher_shortcut(&ev) == 0);

  ev = key_ev(ND_KEY_TAB, ND_MOD_ALT);
  CHECK(nd_is_launcher_shortcut(&ev) == 0);

  ev = key_ev(ND_KEY_ESC, ND_MOD_ALT);
  CHECK(nd_is_launcher_shortcut(&ev) == 0);

  ev      = key_ev(' ', ND_MOD_ALT);
  ev.type = ND_EV_MOUSE_DOWN;
  CHECK(nd_is_launcher_shortcut(&ev) == 0);

  printf("launcher-shortcut: PASS\n");
  return 0;
}
