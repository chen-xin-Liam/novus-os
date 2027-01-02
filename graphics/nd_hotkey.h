/**
 * Novus OS - global hotkey framework.
 *
 * The shell used to carry its global shortcuts as hard-coded predicates in
 * the window manager (Alt+Space to open the launcher, Alt+Tab to walk the
 * window list, Alt+F4 to close, Ctrl+Space for the input method). This
 * module turns them into a small table that software can query, rebind,
 * disable and render as a preview:
 *
 *   - every action has a default chord and can be rebound to Ctrl/Alt/Shift
 *     plus a printable key or a special key;
 *   - a candidate binding that collides with another enabled action is
 *     refused and the conflicting action is reported;
 *   - the current table formats as a readable chord list for the preview
 *     card and serialises to /Novus/kernel/core/hotkeys.cfg;
 *   - while capture mode is on the window manager delivers keys to the
 *     focused window instead of firing global shortcuts, so the settings
 *     page can record arbitrary combinations (including Alt+F4).
 *
 * The module is pure C with no kernel/VFS dependency so it can be tested
 * on the host; persistence lives in kernel/hotkey_cfg.c.
 */

#ifndef NOVUS_ND_HOTKEY_H
#define NOVUS_ND_HOTKEY_H

#include "uefi.h"
#include "nd_input.h"

#define ND_HOTKEY_ACTION_COUNT 7
#define ND_HOTKEY_MAX_SLOTS    8u

#define ND_HOTKEY_OK           0
#define ND_HOTKEY_EINVAL       1
#define ND_HOTKEY_ECONFLICT    2
#define ND_HOTKEY_EBADACTION   3

#define ND_HOTKEY_NO_CONFLICT  (-1)

typedef enum {
  ND_HOTKEY_LAUNCHER = 0,      /* open / close the launcher */
  ND_HOTKEY_CLOSE_WINDOW = 1,  /* close the focused window */
  ND_HOTKEY_WINDOW_NEXT = 2,   /* walk the window list forward */
  ND_HOTKEY_WINDOW_PREV = 3,   /* walk the window list backward */
  ND_HOTKEY_SHOW_DESKTOP = 4,  /* minimize all / restore them */
  ND_HOTKEY_PREVIEW = 5,       /* show the shortcut preview card */
  ND_HOTKEY_IME_TOGGLE = 6     /* switch the input method */
} nd_hotkey_action_t;

typedef struct {
  UINT32 key;     /* ASCII codepoint or ND_KEY_* */
  UINT8  mods;    /* ND_MOD_CTRL / ND_MOD_ALT / ND_MOD_SHIFT */
  UINT8  enabled; /* 0 = action is unbound */
  UINT8  pad[2];
} nd_hotkey_binding_t;

/* Restore every action to its documented default and leave capture mode. */
void nd_hotkey_reset_all(void);

/* Restore one action to its default. Returns ND_HOTKEY_OK or EBADACTION. */
int nd_hotkey_reset_action(int action);

const nd_hotkey_binding_t *nd_hotkey_binding(int action);

/* Increments on every change so the shell can rebuild its preview card. */
UINT32 nd_hotkey_version(void);

/* Action that caused the last ECONFLICT, or ND_HOTKEY_NO_CONFLICT. */
int nd_hotkey_last_conflict(void);

/* 1 when key+mods is a legal global chord: at least Ctrl or Alt, only
 * Shift/Ctrl/Alt modifiers, printable ASCII (except '+' which has no
 * unambiguous text form) or a special ND_KEY_* code. */
int nd_hotkey_validate(UINT32 key, UINT8 mods);

/* Rebind/enable one action. Returns ND_HOTKEY_OK, EINVAL (illegal chord),
 * ECONFLICT (another enabled action already owns it) or EBADACTION. The
 * conflicting action is available through nd_hotkey_last_conflict(). */
int nd_hotkey_set_binding(int action, UINT32 key, UINT8 mods, int enabled);

/* Return the action an event fires, or -1. Exact modifier match; letter
 * keys compare case-insensitively. Returns -1 while capture mode is on. */
int nd_hotkey_match(const nd_event_t *ev);
int nd_hotkey_matches(int action, const nd_event_t *ev);

int  nd_hotkey_set_capture(int on);
int  nd_hotkey_capture(void);

const char *nd_hotkey_action_id(int action);
int nd_hotkey_action_from_id(const char *id);
const char *nd_hotkey_key_name(UINT32 key);

/* Render a chord as "Ctrl+Alt+Shift+Key" (modifier order Ctrl, Alt, Shift).
 * Returns the length written, excluding the NUL. */
UINT32 nd_hotkey_format_chord(UINT32 key, UINT8 mods, char *out, UINT32 cap);
/* Render an action's binding; returns 0 and an empty string when disabled. */
UINT32 nd_hotkey_format(int action, char *out, UINT32 cap);

/* Parse "action=chord" / "action=off" lines, '#' comments and CRLF. Applies
 * each line through nd_hotkey_set_binding(); invalid or conflicting lines
 * are skipped. Returns the number of lines applied. Stops at NUL. */
int nd_hotkey_parse_config(const char *text, UINT32 len);

/* Serialise the current table as text (newline terminated). Always NUL
 * terminates when cap > 0; returns the number of bytes written. */
UINT32 nd_hotkey_serialize(char *out, UINT32 cap);

#endif /* NOVUS_ND_HOTKEY_H */
