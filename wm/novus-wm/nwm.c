/**
 * Novus OS - Novus-WM: windows, z-order, focus, input routing, compositor
 * and the IPC server side of the protocol (M6).
 *
 * Layering on screen, bottom to top:
 *
 *   desktop gradient + the M5 shell scene   (nvgui, drawn by nd_demo)
 *   WM windows                              (this file)
 *   mouse pointer                           (nd_hal save-under)
 *
 * Everything the WM draws goes through nd_surface_set_clip(), so a window
 * can never paint outside its own rectangle: that is README 10.4's
 * "窗口裁剪，避免窗口越界渲染" done at the compositor instead of trusting
 * clients.
 *
 * Windows are drawn from a command list the owner sent with NWM_REQ_DRAW,
 * not from client memory. A client that exits therefore leaves nothing
 * dangling; its window is closed by the owner-liveness sweep.
 */

#include "kernel.h"
#include "klog.h"
#include "ipc.h"
#include "sched.h"
#include "nd.h"
#include "nd_theme.h"
#include "nd_wallpaper.h"
#include "nd_input.h"
#include "nd_shortcut.h"
#include "nd_ime.h"
#include "nvgui.h"
#include "nwm.h"
#include "novus/usb.h"
#include "nwm_proto.h"
#include "power.h"
#if CONFIG_NOVUS_DWM
#include <stddef.h>
#include "vidmem.h"
#include "mm.h"
#include "crtc.h"
#endif

#if CONFIG_NOVUS_WM

#define NWM_SHADOW   (nd_metrics()->shadow_elevation_4)
#define NWM_CORNER   12  /* Windows 11 window frame corner radius */
#define NWM_MIN_W    120
#define NWM_MIN_H    48
/* Bottom strip the shell's floating taskbar pill occupies: 56 px of pill
 * plus its 10 px gap to the screen edge. */
#define NWM_BAR_H    66
/* Windows 11 caption buttons: 46x32 hit areas, flush with the top-right
 * corner, no gaps - the hover highlight is the only affordance. */
#define NWM_BTN      46
#define NWM_BTN_GAP  0
/* Frames the open animation runs for. The compositor ticks once per timer
 * tick, so this is roughly an eighth of a second at 60 Hz - short enough
 * that a window never feels unresponsive, long enough that the ease is
 * visible. */
#define NWM_REVEAL_FRAMES 8u
/* Ticks the focused window's title band pulses with the accent colour after
 * each key. Clients that repaint on key input still show the pulse; ones that
 * never submit a frame after a keystroke (blank content) at least show that
 * the key reached the window, which is what the keyboard smoke test checks. */
#define NWM_KEY_FLASH_FRAMES 96u
/* Double-click on a caption toggles maximize, the way every desktop does.
 * nd_event_t carries no timestamp, so the pair is judged on the scheduler
 * tick - 100 Hz, which makes 50 ticks the usual half-second window. The
 * two presses also have to stay within a few pixels of each other: a shaky
 * hand drifts a pixel or two, a deliberate second click somewhere else on
 * the band does not. */
#define NWM_DBLCLICK_TICKS 50u
#define NWM_DBLCLICK_SLOP  4

typedef struct {
  UINT8     used;
  UINT32    id;
  UINT64    owner;
  char      title[NWM_TITLE_MAX];
  nd_rect_t rect;  /* frame rect, title bar included */
  UINT8     state; /* 0 normal, 1 minimized, 2 maximized */
  UINT8     was_max; /* minimized while maximized: restore to maximized */
  UINT8     alpha; /* content effect: 255 opaque .. 0 invisible */
  /* Open animation: frames still to play. The shell fades a new window in
   * along an ease-out curve instead of having it appear at full strength. */
  UINT8     reveal;
  /* v1.3: NWM_F_CREATE_MODAL. A modal window is the only one that sees the
   * pointer and the keyboard while it is up (see modal_index()). */
  UINT8     modal;
  UINT32    draw_n;
  nwm_cmd_t draw[NWM_MAX_CMDS];
  /* v1.1 content list: shapes and text runs a client appends one message
   * at a time (nwm_proto.h NWM_REQ_CLEAR/SHAPE/TEXT). Kept per window so
   * the compositor can replay it after any repaint, which is what makes
   * damage-driven redraw work at all. */
  UINT32      shape_n;
  nwm_shape_t shape[NWM_MAX_SHAPES];
  UINT32      text_n;
  nwm_text_t  text[NWM_MAX_TEXTS];
  /* A frame in flight. CLEAR starts it, SHAPE/TEXT fill it and INVALIDATE
   * commits: until then the compositor keeps replaying the previous list,
   * so a repaint caused by another window cannot show half a frame. */
  UINT32      pend_shape_n;
  nwm_shape_t pend_shape[NWM_MAX_SHAPES];
  UINT32      pend_text_n;
  nwm_text_t  pend_text[NWM_MAX_TEXTS];
  UINT8       frame_open;
  /* Append-only update: a client that draws without CLEAR adds to the list it
   * already published (that is how a one-field refresh avoids re-sending a
   * 280-item page). `patch` is the area those additions cover, measured with
   * the same font metrics the compositor paints with, so INVALIDATE can damage
   * just that instead of the whole client area. */
  nd_rect_t   patch;
  UINT8       patch_used;
  UINT8       patch_pad[3];
  /* Submission counter: every SHAPE/TEXT takes the next number, which is how
   * the frame is replayed in the order the program drew instead of all fills
   * first and all text after. A layer that paints over a client needs that. */
  UINT16      seq_n;
  UINT16      seq_pad;
  nd_rect_t restore; /* geometry to come back to from maximized */
#if CONFIG_NOVUS_DWM
  /* v2: a redirected surface owned by this window. 0 handle means the window
   * still uses the v1 display list; a non-zero handle is a shared vidmem
   * object presented to the user-space compositor on flip. */
  UINT32      surface_handle;
  UINT32      surface_w, surface_h;
  INT32       surface_x, surface_y;
  UINT8       surface_valid;
  UINT8       surface_fit;
  UINT8       v2_pad[3];
#endif
} nwm_window_t;

static nwm_window_t g_wins[NWM_MAX_WINDOWS];
static UINT8     g_z[NWM_MAX_WINDOWS]; /* window indices, bottom -> top */
static UINT32    g_zcount;
/* The windows in the order they last held the keyboard, newest first. Alt+Tab
 * walks this, not the z stack: minimizing leaves a window where it was in the
 * stack, so "the window below the front one" is whatever happened to sit
 * behind it, not the one the user was working in a moment ago. */
static UINT8     g_mru[NWM_MAX_WINDOWS];
static UINT32    g_mru_count;
static UINT64    g_port;      /* the "nwm" port id */
static INT32     g_mouse_x;   /* last pointer position, for hover states */
static INT32     g_mouse_y;
static UINT32    g_next_id;
static int       g_ready;
static int       g_focus;   /* index, -1 = the shell */
/* The window the shell's text field took the keyboard away from, so the tick
 * can hand it back once the shell is done with it (nwm_shell_release). */
static int       g_focus_stash = -1;
static int       g_drag;    /* index being dragged by its title bar */
static int       g_capture; /* index that received the press */
/* A press on a caption button (close / maximize / minimize) is fully
 * consumed by the WM: it acts on the press, so the release that follows
 * belongs to nobody. Without this latch the release falls through
 * hit_test() - the window is already gone by then - and lands on the
 * desktop, where it counts as a click on whatever icon sits underneath:
 * closing a window also launched the app behind the X. */
static UINT8     g_swallow_up;

/* Last press that landed on a title band whose caption button it missed:
 * window index (-1 none), the tick it arrived on and the point. Only kept
 * for the double click, and forgotten by any press that goes elsewhere. */
static int       g_click_win = -1;
static UINT32    g_click_tick;
static INT32     g_click_x;
static INT32     g_click_y;
/* Where the current caption drag started. A press that barely moves is a
 * click, not a move, so the double-click pair survives a shaky hand; a drag
 * that travelled is a move, and the next press on the band is a fresh first
 * half. */
static INT32     g_drag_x0;
static INT32     g_drag_y0;

static INT32     g_drag_dx;
static INT32     g_drag_dy;
/* The window whose caption drag started on a maximized frame, or -1. The
 * restore waits for the first movement (see drag_restore_maximized()), so a
 * plain click and a double click still go to the caption buttons. */
static int       g_drag_max = -1;
/* Live edge resize (see frame_edge()): the window being dragged by an edge,
 * which edges, its geometry when the press landed, and where the press was. */
static int       g_rsz = -1;
static UINT8     g_rsz_edge;
static nd_rect_t g_rsz_rect;
static INT32     g_rsz_x0;
static INT32     g_rsz_y0;
static nd_damage_t g_damage;
/* Set by nwm_repaint_all(): the next tick composes the whole screen instead of
 * the damage rectangles, because something other than the WM last touched the
 * glass (the boot report page, a text console). Damage tracking is otherwise
 * exact, which is precisely why an outside writer leaves visible holes. */
static UINT8 g_repaint_all;
static UINT32    g_requests;
static UINT32    g_events;
static UINT32    g_dropped;
/* Delivery path, stage by stage. A keystroke that never reaches the glass
 * used to look exactly like one that did: the `[NWM] key ->` line was written
 * before the send, so it proved only that the WM *tried*, and nothing counted
 * the frames a client committed or the rectangles the compositor painted.
 * These counters plus `snd=` on the key line name the stage that lost it. */
static UINT32    g_key_sent;
static UINT32    g_key_parked;
static UINT32    g_key_flushed;
static UINT32    g_mouse_parked;
static UINT32    g_mouse_flushed;
static UINT32    g_frames;
static UINT32    g_frames_dropped;
static UINT32    g_paints;
static UINT32    g_liveness_tick;
/* Keystroke latency ladder. When a key is pressed the four stages are stamped
 * in ticks, so "typing feels slow" becomes "stage X held it for N ticks"
 * without a serial line per stage: A is the decoder producing the event, B the
 * WM putting it in the client's port, C the client's first request after it
 * woke up, D the frame that finally contained it reaching the glass. */
static UINT32    g_kt_a;
static UINT32    g_kt_b;
static UINT32    g_kt_c;
static UINT32    g_kt_stage; /* 0 idle, 1 at A, 2 at B, 3 at C */
static UINT32    g_kt_n;
static UINT32    g_kt_lost;
static UINT32    g_kt_fast;  /* presses answered within one slice */
static UINT32    g_kt_win;   /* window the pending keystroke went to */
static UINT32    g_kt_skip;  /* invalidates from other windows, not ours */
static UINT32    g_kt_d1;    /* worst A->B */
static UINT32    g_kt_d2;    /* worst B->C */
static UINT32    g_kt_d3;    /* worst C->D */
/* One-shot probe for the stage between B and C: the ladder only says how long
 * the whole client half took, and "the client woke late" and "the client woke
 * at once and then spent a second building its list" need different fixes.
 * These two stamps bracket the wake itself. */
static UINT32    g_key_t_b;
static UINT32    g_key_t_first;
static UINT64    g_key_t_pid;
static UINT32    g_next_stats;
static UINT32    g_full_log;
/* Client-window IME mode: 0 passes keys straight through (English), 1
 * composes pinyin and forwards the committed codepoint. Ctrl+Space toggles
 * it; the shell's own text boxes keep their independent mode. */
static int       g_ime_client;
/* Keyboard feedback pulse: frames left, the window index that received the
 * key (-1 = none) and the key itself (its low bit picks one of two tints, so
 * consecutive different keys never leave an identical frame behind). See
 * NWM_KEY_FLASH_FRAMES. */
static UINT32    g_key_flash;
static int       g_key_flash_win;
static UINT32    g_key_flash_key;

/* Screenshot capture hides selected windows while it recomposes a clean
 * frame into nd_canvas(); paint_window() skips any slot marked here. */
static UINT8     g_capture_hide[NWM_MAX_WINDOWS];

/* ---- small helpers ---------------------------------------------------- */

static nd_surface_t *screen(void) { return nd_screen(); }

/* Composite target: the display stack's off-screen buffer. Painting
 * straight into the framebuffer forces the scene into two passes - the
 * shell first, which covers any window in the damage rectangle, then the
 * window again - and the screen shows that intermediate state for as long
 * as the second pass takes. Composing off-screen and presenting once means
 * the visible screen only ever holds finished frames. */
static nd_surface_t *target(void) { return nd_canvas(); }

/* Add to the frame's damage. The list, not a single bounding box: a clock
 * tick and a pointer move are two small patches, and on a machine with no
 * 2D engine the box between them would be the whole frame budget. */
static void damage(nd_rect_t r) { nd_damage_add(&g_damage, r); }

/* A window's shadow reaches NWM_SHADOW pixels past the frame, so the
 * pixels it owns are not the pixels it repaints (same rule as nvgui). */
static void damage_frame(nd_rect_t r) {
  damage(nd_rect(r.x - NWM_SHADOW, r.y - NWM_SHADOW + 2,
                 r.w + NWM_SHADOW * 2, r.h + NWM_SHADOW * 2));
}

static int win_index(UINT32 id) {
  UINT32 i;

  for (i = 0; i < NWM_MAX_WINDOWS; i++) {
    if (g_wins[i].used && g_wins[i].id == id) {
      return (int)i;
    }
  }
  return -1;
}

static nwm_window_t *win_get(UINT32 id) {
  int i = win_index(id);

  return (i >= 0) ? &g_wins[i] : 0;
}

static nd_rect_t client_rect(const nwm_window_t *w) {
  return nd_rect(w->rect.x + 1, w->rect.y + NWM_TITLE_H, w->rect.w - 2,
                 w->rect.h - NWM_TITLE_H - 1);
}

/* Shrink a byte count until it ends on a UTF-8 codepoint boundary. Titles
 * and display-list text are byte strings with a fixed cap; cutting one in
 * the middle of a Chinese character would render U+FFFD. */
static UINT32 utf8_prefix_len(const char *s, UINT32 n) {
  while (n > 0u && ((UINT8)s[n] & 0xC0u) == 0x80u) {
    n--;
  }
  return n;
}

static void z_take_out(int idx) {
  UINT32 i, j = 0;

  for (i = 0; i < g_zcount; i++) {
    if ((int)g_z[i] != idx) {
      g_z[j++] = g_z[i];
    }
  }
  g_zcount = j;
}

static void z_raise(int idx) {
  z_take_out(idx);
  if (g_zcount < NWM_MAX_WINDOWS) {
    g_z[g_zcount++] = (UINT8)idx;
  }
}

/* The topmost modal window, or -1. A modal window is a small sheet on top
 * of the window that opened it (a property dialog): while it is up it owns
 * the pointer and the keyboard, which is what makes the dialog modal. */
static int modal_index(void) {
  UINT32 i;

  for (i = g_zcount; i > 0u; i--) {
    nwm_window_t *w = &g_wins[g_z[i - 1u]];

    if (w->used && w->modal != 0u && w->state != 1u) {
      return (int)g_z[i - 1u];
    }
  }
  return -1;
}

/* Topmost window under the point, or -1. Minimized windows are out of
 * the picture entirely, which is what "minimized" means here. */
static int hit_test(INT32 x, INT32 y) {
  UINT32 i;
  int    modal = modal_index();

  if (modal >= 0) {
    /* Outside the sheet there is no window: the press is swallowed rather
     * than going to the window the dialog is covering. */
    return nd_rect_contains(g_wins[modal].rect, x, y) ? modal : -1;
  }
  for (i = g_zcount; i > 0u; i--) {
    nwm_window_t *w = &g_wins[g_z[i - 1u]];

    if (w->used && w->state != 1u && nd_rect_contains(w->rect, x, y)) {
      return (int)g_z[i - 1u];
    }
  }
  return -1;
}

static UINT32 g_evt_log;

/* ---- keyboard backlog ---------------------------------------------------
 *
 * deliver_try() reports whatever the client's IPC queue cannot take. For pointer
 * movement that is harmless, because the next sample supersedes it, but a
 * dropped keystroke is silent data loss in the middle of a word. Typing an
 * address into the browser at a normal speed produced "abchttp://10.0.2.2:8":
 * every keystroke makes that client repaint a whole page, and while it is
 * inside that frame its queue is full, so the tail of the address was simply
 * never delivered.
 *
 * A refused key is parked here instead and retried from the tick, which
 * already runs between frames. The ring only has to cover one client's
 * repaint, not a paste, so it stays small and fixed. */
#define NWM_KEY_BACKLOG 24
/* A key that could not be delivered for three seconds has missed its moment:
 * the user has typed past it and the client it belonged to is either gone or
 * wedged. Dropping it bounds how long one bad entry can hold the ring. */
#define NWM_KEY_PARK_TICKS 300u
static nwm_ev_key_t g_key_backlog[NWM_KEY_BACKLOG];
static UINT64       g_key_owner[NWM_KEY_BACKLOG];
static UINT32       g_key_tick[NWM_KEY_BACKLOG];
static UINT32       g_key_head;
static UINT32       g_key_count;
static UINT32       g_key_overflow;
static UINT32       g_key_gone;   /* dropped: the owner's inbox is gone */
static UINT32       g_key_stale;  /* dropped: window closed / entry aged out */

static UINT32 key_park(UINT64 owner, const nwm_ev_key_t *m) {
  UINT32 slot;

  if (g_key_count >= NWM_KEY_BACKLOG) {
    g_key_overflow++;
    return 0;
  }
  slot = (g_key_head + g_key_count) % NWM_KEY_BACKLOG;
  g_key_backlog[slot] = *m;
  g_key_owner[slot] = owner;
  g_key_tick[slot] = (UINT32)sched_ticks();
  g_key_count++;
  return 1u;
}

static void key_drop_head(void) {
  g_key_head = (g_key_head + 1u) % NWM_KEY_BACKLOG;
  g_key_count--;
}

/* Hand parked keys over again. A refused send with a *full* queue stops the
 * flush - the order the user typed has to be kept, and the next tick retries -
 * but every other outcome has to move the head on:
 *
 * - the window or the process is gone (closed while the key was parked: with
 *   pids being task slots, the next window to open can occupy the same pid, so
 *   a key parked for the old window must be matched against the window too);
 * - the client's inbox does not exist (IPC_ENOENT - in tree that is a task
 *   whose inbox could not be created at all, the "[IPC] warning: no inbox for
 *   pid" case) or cannot take the payload;
 * - the entry has been sitting here for NWM_KEY_PARK_TICKS.
 *
 * Before this, the flush returned on *any* error. One entry whose inbox was
 * gone therefore never left the ring: every later keystroke could only park
 * behind it, the ring filled up to NWM_KEY_BACKLOG, and from then on every key
 * was dropped silently - a keyboard that "does not work any more" until the
 * next reboot, with the PS/2 side perfectly healthy. That is the shape of the
 * long session that opened and closed many windows. */
void nwm_key_backlog_flush(void) {
  UINT32 now = (UINT32)sched_ticks();

  while (g_key_count != 0u) {
    UINT64 owner = g_key_owner[g_key_head];
    nwm_window_t *w;
    int rc;

    if ((UINT32)(now - g_key_tick[g_key_head]) >= NWM_KEY_PARK_TICKS) {
      g_key_stale++;
      key_drop_head();
      continue;
    }
    w = win_get(g_key_backlog[g_key_head].win);
    if (w == 0 || w->owner != owner) {
      /* Window closed, or its id now belongs to somebody else. */
      g_key_stale++;
      key_drop_head();
      continue;
    }
    if (sched_find_pid(owner) == 0) {
      /* The window is gone; nobody is waiting for these keys any more. */
      g_key_stale++;
      key_drop_head();
      continue;
    }
    rc = ipc_send(owner, NWM_PID_SHELL, NWM_EV_KEY, IPC_F_REPLY,
                  &g_key_backlog[g_key_head], sizeof(nwm_ev_key_t));
    if (rc == IPC_EBUSY) {
      return; /* queue still full: keep the order, retry next tick */
    }
    if (rc != IPC_OK) {
      /* No inbox to answer: nothing this entry can ever reach again. */
      g_key_gone++;
      key_drop_head();
      continue;
    }
    /* A parked key reaches the client here, not in deliver_key(): stamp the
     * ladder's B stage now so the measured latency covers the wait the user
     * actually saw instead of timing out as a lost press. */
    if (g_kt_stage == 1u) {
      g_kt_b = (UINT32)sched_ticks();
      g_kt_win = g_key_backlog[g_key_head].win;
      g_kt_stage = 2u;
    }
    key_drop_head();
    g_events++;
    g_key_flushed++;
  }
}

UINT32 nwm_key_backlog_depth(void) { return g_key_count; }

/* One send, with the answer kept: 1 delivered (or inline to the shell), 0 the
 * queue is full and a retry can still succeed, -1 the receive end is gone and
 * retrying is pointless. */
static int deliver_try(UINT64 owner, UINT16 type, const void *payload,
                       UINT32 len) {
  int rc;

  if (owner == NWM_PID_SHELL) {
    return 1; /* the shell is dispatched inline, in absolute coordinates */
  }
  rc = ipc_send(owner, NWM_PID_SHELL, type, IPC_F_REPLY, payload, len);
  if (rc == IPC_OK) {
    g_events++;
    if (g_evt_log < 12u) {
      g_evt_log++;
      kputs("[NWM] event ");
      kputs_hex(type);
      kputs(" -> pid ");
      kputs_hex(owner);
      kputs("\n");
    }
    return 1;
  }
  return (rc == IPC_EBUSY) ? 0 : -1;
}

/* ---- state-event backlog ------------------------------------------------
 *
 * Keys, clicks and notches are parked because the client acts on each one
 * exactly once. FOCUS, RESIZE and CLOSE are the other half of the same
 * problem: they are not samples, they are *states*, and a lost one leaves the
 * client in the wrong one for the rest of its life.
 *
 *  - a lost CLOSE is the worst of the three. The title-bar button and the
 *    taskbar menu both answer a close by sending NWM_EV_CLOSE and destroying
 *    the window right after, so a client whose queue happened to be full never
 *    learns that its window is gone: its process keeps running, keeps
 *    repainting a window id that no longer exists, and never exits.
 *  - a lost FOCUS leaves a client drawing a caret in a window that does not
 *    have the keyboard (or hiding one in the window that does).
 *  - a lost RESIZE leaves it rendering a full screen of content into a buffer
 *    laid out for the old size - the "window maximized into a garbled page"
 *    shape.
 *
 * Unlike a keystroke these coalesce: only the latest FOCUS/RESIZE for a given
 * window matters, so the ring keeps one entry per (owner, window, type) and a
 * newer state overwrites the parked one instead of queueing behind it. */
#define NWM_STATE_BACKLOG 8
#define NWM_STATE_PARK_TICKS 300u
#define NWM_STATE_PAYLOAD 16

typedef struct {
  UINT64 owner;
  UINT32 win;
  UINT32 tick;
  UINT16 type;
  UINT16 len;
  UINT8  used;
  UINT8  pad[3];
  UINT8  payload[NWM_STATE_PAYLOAD];
} nwm_state_t;

static nwm_state_t g_st[NWM_STATE_BACKLOG];
static UINT32      g_st_parked;   /* states that had to be parked */
static UINT32      g_st_flushed;  /* parked states finally delivered */
static UINT32      g_st_overflow; /* dropped: no free slot */
static UINT32      g_st_gone;     /* dropped: owner gone or entry aged out */

/* Park one state. Returns 0 when there was no room. */
static UINT32 state_park(UINT64 owner, UINT32 win, UINT16 type,
                         const void *payload, UINT32 len) {
  UINT32 i;
  UINT32 free_slot = NWM_STATE_BACKLOG;

  if (len > NWM_STATE_PAYLOAD) {
    return 0;
  }
  for (i = 0; i < NWM_STATE_BACKLOG; i++) {
    if (g_st[i].used != 0u && g_st[i].owner == owner && g_st[i].win == win &&
        g_st[i].type == type) {
      /* Same state, newer value: overwrite in place, keep the slot. */
      g_st[i].len = (UINT16)len;
      g_st[i].tick = (UINT32)sched_ticks();
      memset(g_st[i].payload, 0, sizeof(g_st[i].payload));
      if (len != 0u) {
        memcpy(g_st[i].payload, payload, len);
      }
      g_st_parked++;
      return 1u;
    }
    if (g_st[i].used == 0u && free_slot == NWM_STATE_BACKLOG) {
      free_slot = i;
    }
  }
  if (free_slot == NWM_STATE_BACKLOG) {
    g_st_overflow++;
    return 0u;
  }
  g_st[free_slot].used = 1u;
  g_st[free_slot].owner = owner;
  g_st[free_slot].win = win;
  g_st[free_slot].type = type;
  g_st[free_slot].len = (UINT16)len;
  g_st[free_slot].tick = (UINT32)sched_ticks();
  memset(g_st[free_slot].payload, 0, NWM_STATE_PAYLOAD);
  if (len != 0u) {
    memcpy(g_st[free_slot].payload, payload, len);
  }
  g_st_parked++;
  return 1u;
}

static void state_slot_free(UINT32 i) {
  g_st[i].used = 0u;
  g_st[i].owner = 0u;
  g_st[i].win = 0u;
  g_st[i].type = 0u;
  g_st[i].len = 0u;
}

/* Send a state, parking it when the client's queue is full. A state whose
 * owner has already gone is not worth a slot - but the state itself is not
 * dropped silently either: g_dropped has to keep meaning "this client never
 * heard about something". */
static void state_post(UINT64 owner, UINT32 win, UINT16 type,
                       const void *payload, UINT32 len) {
  int rc = deliver_try(owner, type, payload, len);

  if (rc > 0 || rc < 0) {
    if (rc < 0) {
      g_dropped++;
    }
    return;
  }
  if (state_park(owner, win, type, payload, len) == 0u) {
    g_dropped++;
  }
}

void nwm_state_backlog_flush(void) {
  UINT32 now = (UINT32)sched_ticks();
  UINT32 i;

  for (i = 0; i < NWM_STATE_BACKLOG; i++) {
    int rc;

    if (g_st[i].used == 0u) {
      continue;
    }
    if ((UINT32)(now - g_st[i].tick) >= NWM_STATE_PARK_TICKS) {
      /* Three seconds late: the client has already repainted (or exited)
       * around this state, handing it an old focus or size is worse than
       * telling the truth by the counters. */
      g_st_gone++;
      state_slot_free(i);
      continue;
    }
    rc = deliver_try(g_st[i].owner, g_st[i].type, g_st[i].payload,
                     g_st[i].len);
    if (rc == 0) {
      continue; /* still full: leave it parked */
    }
    if (rc > 0) {
      g_st_flushed++;
    } else {
      g_st_gone++;
    }
    state_slot_free(i);
  }
}

UINT32 nwm_state_backlog_depth(void) {
  UINT32 i;
  UINT32 n = 0;

  for (i = 0; i < NWM_STATE_BACKLOG; i++) {
    if (g_st[i].used != 0u) {
      n++;
    }
  }
  return n;
}

/* Kernel-call mode: a Win32 process cannot send IPC, so the kernel drives
 * these handlers directly and reads the answer from the two words below. */
static int   g_kernel_call;
static INT32 g_kernel_status;
static UINT32 g_kernel_win;

static void reply(UINT64 to, UINT32 win, INT32 status) {
  nwm_rsp_t rsp;

  memset(&rsp, 0, sizeof(rsp));
  rsp.win = win;
  rsp.status = status;
  (void)ipc_send(to, NWM_PID_SHELL,
                 (status == NWM_OK) ? NWM_RSP_OK : NWM_RSP_ERR, IPC_F_REPLY,
                 &rsp, sizeof(rsp));
}

/* Asynchronous requests get no acknowledgement. A client that only reads
 * its inbox for events would otherwise find it full of replies to its own
 * MOVEs - the queue is bounded, and the events would be the messages that
 * get dropped. CREATE must answer (the window id is the result), and an
 * error is always reported so a buggy client can see it. */
static void ack(const ipc_msg_t *m, UINT32 win, INT32 status) {
  /* A kernel caller has no inbox to reply to: the answer is handed back
   * through these two words instead of a message. Everything else about
   * the handler is unchanged, which is the point - the ownership checks
   * and the window table are the same ones an IPC client goes through. */
  if (g_kernel_call) {
    g_kernel_status = status;
    g_kernel_win = win;
    return;
  }
  if (status != NWM_OK || m->hdr.type == NWM_REQ_CREATE ||
      (m->hdr.flags & IPC_F_SYNC) != 0u) {
    reply(m->hdr.sender, win, status);
  }
}

/* Move a window to the front of the most-recently-used order. Every real focus
 * move calls this, so the list is always the order the user last worked in.
 * Entries whose window is gone are pruned here: this is the one place that
 * rebuilds the list, so nothing else has to remember to remove a window. */
static void mru_touch(int idx) {
  UINT8  next[NWM_MAX_WINDOWS];
  UINT32 i;
  UINT32 n = 1;

  next[0] = (UINT8)idx;
  for (i = 0; i < g_mru_count && n < NWM_MAX_WINDOWS; i++) {
    UINT8 w = g_mru[i];

    if ((int)w == idx || g_wins[w].used == 0u) {
      continue;
    }
    next[n++] = w;
  }
  for (i = 0; i < n; i++) {
    g_mru[i] = next[i];
  }
  g_mru_count = n;
}

/* Focus is stored as a window-array index (the public id is only for events).
 * A transition sends focus events to eligible owners and updates the
 * scheduler's foreground weight; -1 selects the shell and clears that weight. */
static void focus_set(int idx) {
  nwm_ev_focus_t ev;
  int           old = g_focus;

  if (old == idx) {
    return;
  }
  if (old >= 0 && g_wins[old].used) {
    memset(&ev, 0, sizeof(ev));
    ev.win = g_wins[old].id;
    ev.focused = 0;
    state_post(g_wins[old].owner, g_wins[old].id, NWM_EV_FOCUS, &ev,
               sizeof(ev));
    /* Only the title band changes colour on focus. Damaging the whole
     * window forced the client to re-send a full display list and turned a
     * click on one window into a full-screen composite. */
    damage(nd_rect(g_wins[old].rect.x, g_wins[old].rect.y,
                   g_wins[old].rect.w, NWM_TITLE_H));
  }
  g_focus = idx;
  /* A real focus move retires the stash: the window the shell took the
   * keyboard from is no longer the one that should get it back. */
  if (idx >= 0) {
    g_focus_stash = -1;
    mru_touch(idx); /* every hand-over is what Alt+Tab walks */
  }
  (void)sched_set_foreground(idx >= 0 && g_wins[idx].owner != NWM_PID_SHELL
                                 ? g_wins[idx].owner : SCHED_FOREGROUND_NONE);
  if (idx >= 0) {
    memset(&ev, 0, sizeof(ev));
    ev.win = g_wins[idx].id;
    ev.focused = 1;
    state_post(g_wins[idx].owner, g_wins[idx].id, NWM_EV_FOCUS, &ev,
               sizeof(ev));
    damage(nd_rect(g_wins[idx].rect.x, g_wins[idx].rect.y,
                   g_wins[idx].rect.w, NWM_TITLE_H));
  }
}

static void clamp_rect(nd_rect_t *r) {
  nd_surface_t *s = screen();
  INT32         sw = (s != 0) ? s->w : 1024;
  INT32         sh = (s != 0) ? s->h : 768;
  /* The shell floats its taskbar pill over the bottom of the screen. A
   * window that reached the raw screen edge lost its last line behind the
   * pill - the file manager's status hint and the settings window's footer
   * both did. Keep the (resolution-scaled) bar free so a window always ends
   * above it. */
  INT32 work_h = sh - ng_ui_px(NWM_BAR_H);

  if (work_h < NWM_MIN_H) {
    work_h = NWM_MIN_H;
  }
  if (r->w < NWM_MIN_W) {
    r->w = NWM_MIN_W;
  }
  if (r->h < NWM_MIN_H) {
    r->h = NWM_MIN_H;
  }
  if (r->w > sw) {
    r->w = sw;
  }
  if (r->h > work_h) {
    r->h = work_h;
  }
  if (r->x < 0) {
    r->x = 0;
  }
  if (r->y < 0) {
    r->y = 0;
  }
  if (r->x + r->w > sw) {
    r->x = sw - r->w;
  }
  if (r->y + r->h > work_h) {
    r->y = work_h - r->h;
  }
}

static void win_unminimize(nwm_window_t *w);
static void notify_client_size(nwm_window_t *w);

int nwm_activate_owner(UINT64 owner) {
  INT32 z;
  for (z = (INT32)g_zcount - 1; z >= 0; z--) {
    UINT32 i = g_z[z];
    nwm_window_t *w = &g_wins[i];
    if (w->used && w->owner == owner) {
      INT32 ow = client_rect(w).w;
      INT32 oh = client_rect(w).h;
      /* A minimized window keeps its pre-minimize geometry: do not stamp
       * state 0 over a maximized one, and do not lose the restore rect. */
      win_unminimize(w);
      z_raise((int)i);
      focus_set((int)i);
      damage_frame(w->rect);
      if (client_rect(w).w != ow || client_rect(w).h != oh) {
        notify_client_size(w);
      }
      return 1;
    }
  }
  return 0;
}

/* ---- compositor ------------------------------------------------------- */

/* One drawing primitive. Both display-list formats (the M6 command
 * array and the v1.1 shape list) end up here, so a client of either
 * version draws identically and there is one place to add an op. */
static void paint_shape(nd_rect_t client, UINT8 op, INT32 x, INT32 y, INT32 w,
                        INT32 h, UINT32 color, INT32 thickness, INT32 radius) {
  nd_surface_t *s = target();
  nd_rect_t     r = nd_rect(client.x + x, client.y + y, w, h);

  switch (op) {
  case NWM_OP_FILL:
    nd_fill_rect(s, r, color);
    break;
  case NWM_OP_FRAME:
    nd_frame(s, r, (thickness > 0) ? thickness : 1, color);
    break;
  /* A line op is one pixel thick, so a client that hands the run length in
   * either field still means the same line: take the longer side. Clients
   * have always put the length of a VLINE in `w` (w = ui::ch(), h = 1), and
   * reading only `h` silently collapsed every vertical rule in the shell to
   * a single pixel. */
  case NWM_OP_HLINE:
    nd_hline(s, r.x, r.x + ((r.w > r.h) ? r.w : r.h), r.y, color);
    break;
  case NWM_OP_VLINE:
    nd_vline(s, r.x, r.y, r.y + ((r.h > r.w) ? r.h : r.w), color);
    break;
  case NWM_OP_CIRCLE:
    nd_circle(s, r.x, r.y, (w > 0) ? w : 1, color);
    break;
  case NWM_OP_ROUND_FILL:
    nd_round_rect(s, r, (radius > 0) ? radius : 1, color);
    break;
  case NWM_OP_ROUND_FRAME:
    nd_round_frame(s, r, (radius > 0) ? radius : 1,
                   (thickness > 0) ? thickness : 1, color);
    break;
  case NWM_OP_LINE:
    nd_line(s, r.x, r.y, r.x + r.w, r.y + r.h, color);
    break;
  case NWM_OP_ELLIPSE:
    nd_ellipse(s, r.x, r.y, w, h, color);
    break;
  case NWM_OP_ELLIPSE_FILL:
    nd_fill_ellipse(s, r.x, r.y, w, h, color);
    break;
  default:
    break; /* forward compatible: unknown ops are ignored */
  }
}

static void paint_commands(nwm_window_t *w, nd_rect_t client) {
  UINT32 i;

  for (i = 0; i < w->draw_n; i++) {
    const nwm_cmd_t *c = &w->draw[i];

    paint_shape(client, c->op, c->x, c->y, c->w, c->h, c->color,
                (c->pad2 > 0u) ? (INT32)c->pad2 : 1, 0);
  }
}

static UINT8 title_button(const nwm_window_t *w, INT32 x, INT32 y);
static INT32 caption_hover(const nwm_window_t *w);

/* Client content is rectangular, so its background would paint over the
 * window's bottom arcs and leave two square corners. The four corner
 * squares are only 10x10: keep the pixels underneath them, put them back
 * once the content is drawn, and repaint the rounded body inside the arc.
 * That is cheaper than clipping every client command, and it keeps the
 * framebuffer rounds symmetric with the title band. */
static nd_color_t g_corner[4][NWM_CORNER * NWM_CORNER];

static void corner_origin(nd_rect_t r, INT32 c, INT32 *ox, INT32 *oy) {
  *ox = (c & 1) ? r.x + r.w - NWM_CORNER : r.x;
  *oy = (c & 2) ? r.y + r.h - NWM_CORNER : r.y;
}

/* Only the bottom pair is at risk: the title band is drawn with a rounded
 * fill too, so the top arcs are never painted over. Restoring those would
 * cut a notch into a hovered caption button. */
static void save_corners(nd_surface_t *s, nd_rect_t r) {
  INT32 c;

  for (c = 2; c < 4; c++) {
    INT32 ox;
    INT32 oy;
    INT32 x;
    INT32 y;
    INT32 i = 0;

    corner_origin(r, c, &ox, &oy);
    for (y = 0; y < NWM_CORNER; y++) {
      for (x = 0; x < NWM_CORNER; x++) {
        g_corner[c][i++] = nd_get_pixel(s, ox + x, oy + y);
      }
    }
  }
}

static void restore_corners(nd_surface_t *s, nd_rect_t vis, nd_rect_t r,
                            nd_color_t bottom) {
  INT32 c;

  for (c = 2; c < 4; c++) {
    INT32 ox;
    INT32 oy;
    INT32 x;
    INT32 y;
    INT32 i = 0;

    corner_origin(r, c, &ox, &oy);
    for (y = 0; y < NWM_CORNER; y++) {
      for (x = 0; x < NWM_CORNER; x++) {
        nd_pixel(s, ox + x, oy + y, g_corner[c][i++]);
      }
    }
    nd_surface_set_clip(s, nd_rect_intersect(
                              vis, nd_rect(ox, oy, NWM_CORNER, NWM_CORNER)));
    nd_round_rect(s, r, NWM_CORNER, bottom);
  }
  nd_surface_set_clip(s, vis);
}

/* Temporary instrument, kept until the real machine paints a window again:
 * the caption carries what the client delivered (s = shapes, t = text runs,
 * a = legacy draw commands). A window that still looks empty then says on
 * its own face whether the list never arrived at the WM or arrived and was
 * lost while composing, which are two very different bugs. */
static char *cap_lit(char *p, const char *s) {
  while (*s != '\0') {
    *p++ = *s++;
  }
  return p;
}

static char *cap_num(char *p, UINT32 v) {
  char   tmp[10];
  UINT32 n = 0u;

  if (v == 0u) {
    *p++ = '0';
    return p;
  }
  while (v != 0u && n < 9u) {
    tmp[n++] = (char)('0' + (v % 10u));
    v /= 10u;
  }
  while (n != 0u) {
    *p++ = tmp[--n];
  }
  return p;
}

/* Totals of every display list the WM is holding, pushed to the desktop's
 * status label. A window that comes up empty is then either a client that
 * never delivered (s=0 t=0) or a compositor that delivered and lost it
 * (s>0 t>0), and one photograph of the corner settles which. */
static void publish_totals(void) {
  static char last[48] __attribute__((section(".data")));
  char        buf[48];
  char       *p = buf;
  UINT32      wins = 0u, sh = 0u, tx = 0u, dw = 0u;
  UINT32      i;
  UINT8       same = 1u;

  for (i = 0u; i < NWM_MAX_WINDOWS; i++) {
    const nwm_window_t *w = &g_wins[i];

    if (w->used == 0u) {
      continue;
    }
    wins++;
    sh += w->shape_n;
    tx += w->text_n;
    dw += w->draw_n;
  }
  p = cap_lit(p, "wm w=");
  p = cap_num(p, wins);
  p = cap_lit(p, " s=");
  p = cap_num(p, sh);
  p = cap_lit(p, " t=");
  p = cap_num(p, tx);
  p = cap_lit(p, " a=");
  p = cap_num(p, dw);
  *p = '\0';
  /* The stick is the report when it is mounted: the totals go to the boot
   * log (rate limited) and the desktop stays clean. Only a machine whose
   * log never landed keeps the on-screen label. */
  {
    static UINT32 dbg_n __attribute__((section(".data")));

    if (dbg_n < 24u) {
      dbg_n++;
      kputs("[NWM] totals ");
      kputs(buf);
      kputs("\n");
    }
  }
  for (i = 0u; i <= (UINT32)(p - buf); i++) {
    if (buf[i] != last[i]) {
      same = 0u;
      break;
    }
  }
  if (same != 0u) {
    return;
  }
  for (i = 0u; i <= (UINT32)(p - buf) && i + 1u < sizeof(last); i++) {
    last[i] = buf[i];
  }
  /* The status label belongs to the boot verdict and to the shell's own
   * messages: the totals live in the log, and overwriting that label with
   * them only hides the boot diagnostic the log could not deliver. */
}

#if CONFIG_NOVUS_DWM
static void paint_fit_surface(nd_surface_t *dst, const nwm_window_t *w,
                              nd_rect_t client) {
  const vidmem_obj_t *obj;
  const UINT32 *src;
  nd_rect_t r, visible;
  UINT32 sw = w->surface_w, sh = w->surface_h;
  INT32 x, y, width = client.w, height = client.h - w->surface_y;
  if (!w->surface_fit || !w->surface_valid || width <= 0 || height <= 0 ||
      sw == 0u || sh == 0u) return;
  obj = vidmem_get(w->surface_handle);
  if (obj == NULL || obj->owner != w->owner || !obj->owner_active ||
      (UINT64)sw * sh > obj->size / sizeof(UINT32)) return;
  src = phys_to_virt(obj->phys);

  if ((UINT64)width * sh > (UINT64)height * sw) {
    width = (INT32)((UINT64)height * sw / sh);
    if (width == 0) width = 1;
  } else {
    height = (INT32)((UINT64)width * sh / sw);
    if (height == 0) height = 1;
  }
  r = nd_rect(client.x + (client.w - width) / 2,
              client.y + w->surface_y + (client.h - w->surface_y - height) / 2,
              width, height);
  visible = nd_rect_intersect(r, dst->clip);
  for (y = visible.y; y < visible.y + visible.h; y++) {
    UINT64 row = ((UINT64)(y - r.y) * sh / (UINT32)height) * sw;
    for (x = visible.x; x < visible.x + visible.w; x++) {
      UINT64 col = (UINT64)(x - r.x) * sw / (UINT32)width;
      nd_pixel(dst, x, y, src[row + col]);
    }
  }
}
#endif

static void paint_window(nwm_window_t *w, nd_rect_t clip) {
  nd_surface_t     *s = target();
  const ng_theme_t *t;
  nd_rect_t         vis;
  nd_rect_t         client;
  nd_color_t        title_bg;
  UINT8             eff;
  UINT32            i;

  if (w->state == 1u) {
    return; /* minimized */
  }
  if (g_capture_hide[(UINT32)(w - g_wins)] != 0u) {
    return; /* temporarily hidden for a screenshot */
  }
  nd_surface_set_clip(s, clip);
  nd_shadow_fluent(s, w->rect, 4);
  vis = nd_rect_intersect(w->rect, clip);
  if (nd_rect_empty(vis)) {
    return;
  }
  t = &ng_ctx_get()->theme;
  nd_surface_set_clip(s, vis);

  /* Combined opacity: the client's own effect (255 by default) and the
   * open animation. The curve is ease-out cubic: fast first paint, then a
   * decelerating finish, so the window settles instead of blinking on. */
  eff = w->alpha;
  if (w->reveal != 0u) {
    UINT32 t01 = NWM_REVEAL_FRAMES - w->reveal; /* 0 .. FRAMES-1 */
    UINT32 x   = (t01 * 1000u) / NWM_REVEAL_FRAMES;
    UINT32 e   = 1000u - ((1000u - x) * (1000u - x) * (1000u - x)) / 1000000u;
    UINT32 a   = 90u + (165u * e) / 1000u;

    if (a < (UINT32)eff) {
      eff = (UINT8)a;
    }
  }

  save_corners(s, w->rect);
  /* Liquid Glass chrome. The client area keeps an opaque fill (a terminal or
   * a page has to stay readable), while the title band becomes a real pane
   * of glass: the wallpaper behind it is blurred, saturated and tinted, and
   * a specular rim outlines the frame instead of the old flat hairline.
   *
   * The band is deliberately NOT primed with an opaque fill first - whatever
   * the desktop already put under the window is what the glass samples, so
   * the chrome carries the wallpaper's colours instead of a flat grey plate.
   * The client area below is filled further down. */

  /* Title band: Acrylic translucent title bar. */
  title_bg = (g_focus >= 0 && &g_wins[g_focus] == w) ? t->win_title
                                                     : t->win_title_dim;
  if (g_key_flash != 0u && g_key_flash_win == (int)(w - g_wins)) {
    /* Key feedback: mix the title band towards a highlight colour, strongest
     * on the tick the key arrived and fading out. Mixing the colour (instead
     * of blending a rectangle) keeps the rounded corners intact. The tint
     * depends on the key's low bit so two different keys never produce the
     * same frame at the same point of the fade. */
    nd_color_t kc = ((g_key_flash_key & 1u) != 0u)
                        ? ND_RGB(0xFF, 0x8C, 0x00)
                        : t->accent;
    UINT32 k  = (g_key_flash * 200u) / NWM_KEY_FLASH_FRAMES;
    UINT32 ik = 255u - k;

    title_bg = ND_RGB((ND_RED(title_bg) * ik + ND_RED(kc) * k) / 255u,
                      (ND_GREEN(title_bg) * ik + ND_GREEN(kc) * k) / 255u,
                      (ND_BLUE(title_bg) * ik + ND_BLUE(kc) * k) / 255u);
  }
  nd_surface_set_clip(s, nd_rect_intersect(
                            vis, nd_rect(w->rect.x, w->rect.y, w->rect.w,
                                         NWM_TITLE_H)));
  nd_liquid_fill(s, nd_rect(w->rect.x, w->rect.y, w->rect.w, NWM_TITLE_H),
                 NWM_CORNER, 120u);
  nd_liquid_sheen(s, nd_rect(w->rect.x, w->rect.y, w->rect.w, NWM_TITLE_H),
                  NWM_CORNER, 44u);
  /* Focus tint on top of the glass: the active window warms a little, the
   * inactive one stays neutral, which is the only difference the two states
   * need once the frame is translucent. */
  nd_round_blend_rect(s, nd_rect(w->rect.x, w->rect.y, w->rect.w, NWM_TITLE_H),
                      NWM_CORNER, title_bg,
                      (UINT8)((g_focus >= 0 && &g_wins[g_focus] == w) ? 58u
                                                                     : 30u));
  nd_hline(s, w->rect.x + 1, w->rect.x + w->rect.w - 2,
           w->rect.y + NWM_TITLE_H - 1, t->win_border);
  nd_text(s, w->rect.x + 12,
          w->rect.y + (NWM_TITLE_H - (INT32)nd_text_height(w->title, 1)) / 2,
          w->title, t->text, 1);

  /* Caption buttons, drawn by the same helper the shell windows use. A
   * sheet cannot be minimized or maximized, so it only gets a close box. */
  ng_draw_caption(s, w->rect, t, caption_hover(w),
                  (w->modal != 0u) ? 1 : 3);


  (void)i;

  /* Client area. The clip narrows to it, so no command can spill into the
   * decorations or the window next door. */
  client = client_rect(w);
  nd_surface_set_clip(s, nd_rect_intersect(clip, client));
  nd_fill_rect(s, client, t->win_bg);
#if CONFIG_NOVUS_DWM
  paint_fit_surface(s, w, client);
#endif
  paint_commands(w, client);
  {
    UINT32 si = 0;
    UINT32 ti = 0;

    /* Replay in submission order. Two pass-through lists would paint every
     * fill before every text run, so anything a client drew before the layer
     * covered it up (a menu popup over the window's own labels) came back
     * through the fill. Comparing the sequence numbers restores the order the
     * program actually asked for, which is the same order Windows composes in. */
    while (si < w->shape_n || ti < w->text_n) {
      if (ti >= w->text_n ||
          (si < w->shape_n && w->shape[si].seq <= w->text[ti].seq)) {
        const nwm_shape_t *sh = &w->shape[si++];

        paint_shape(client, sh->op, sh->x, sh->y, sh->w, sh->h, sh->color,
                    (sh->op == NWM_OP_ROUND_FRAME) ? 1 : 1, (INT32)sh->pad);
      } else {
        const nwm_text_t *tx = &w->text[ti++];

        if ((tx->flags & NWM_TEXT_ITALIC) != 0u) {
          nd_text_slant(s, client.x + tx->x, client.y + tx->y, tx->text,
                        tx->color, (tx->scale != 0u) ? tx->scale : 1u, 1u);
        } else {
          nd_text(s, client.x + tx->x, client.y + tx->y, tx->text, tx->color,
                  (tx->scale != 0u) ? tx->scale : 1u);
        }
      }
    }
  }
  if (eff < 255u) {
    /* Fade effect: the content is dimmed towards the background. */
    nd_blend_rect(s, client, ND_RGB(0, 0, 0), (UINT8)(255u - eff));
  }
  /* Content painted square over the bottom arcs; give the corners back and
   * draw the hairline last so nothing can cut through it. */
  nd_surface_set_clip(s, vis);
  restore_corners(s, vis, w->rect, t->win_bg);
  /* Specular rim in place of the hairline: bright along the top edge, dimmer
   * at the bottom, so the frame reads as a bevelled piece of glass. */
  nd_round_rim(s, w->rect, NWM_CORNER, 128u, 42u);
  nd_surface_set_clip(s, vis);
}

/* Compose the scene for one clip rectangle into the off-screen buffer.
 * Nothing reaches the glass here; present()/paint_region() own that. */
static void compose(nd_rect_t clip) {
  nd_surface_t *dst = target();
  UINT32        i;

  if (dst == 0 || dst->px == 0) {
    return;
  }
  /* The material samples the wallpaper, never the framebuffer it is writing:
   * on a damage-rectangle repaint the pixels around the rectangle belong to
   * the previous frame, so reading them back would re-tint the same glass on
   * every band (and a moved window would carry its old colours with it). */
  nd_liquid_set_backdrop(nd_wallpaper_backdrop());
  /* Shell underlay first: it owns the desktop gradient and the M5 scene. */
  nd_demo_paint(clip);

  nd_surface_set_clip(dst, nd_rect_intersect(clip, nd_rect(0, 0, dst->w, dst->h)));
  for (i = 0; i < g_zcount; i++) {
    paint_window(&g_wins[g_z[i]], clip);
  }
  /* Pinyin candidates for a client window sit inside that window, above
   * its content but below the shell's overlay layer. */
  if (g_ime_client != 0 && g_focus >= 0 && g_wins[g_focus].used &&
      nd_ime_active()) {
    nd_rect_t c = client_rect(&g_wins[g_focus]);

    nd_ime_draw_at(dst, c.x + 12, c.y + c.h - 64);
  }
  /* The shell's overlay layer (start menu, IME popup) goes above the
   * client windows, the way a start menu does on a real desktop. */
  ng_render_overlay(clip);
  nd_surface_reset_clip(dst);

  /* Top-right HUD with the display-list totals the WM is holding. The status
   * label at the bottom left is the first thing a window covers, and this
   * machine has no serial port: one photograph of the corner then says
   * whether a client never delivered its list (s=0 t=0) or delivered it and
   * the compositor lost it (s>0 t>0). Presented in its own tiny rectangle
   * because the frame's clip does not reach this corner. */
  /* Nothing is measured on the glass any more. The window counters used to
   * be painted into this corner and handed to the boot verdict one frame
   * later; both now live in the log file only, so a screenshot stops being
   * evidence and the desktop stops carrying a diagnostic badge.
   */
  /* One present per composed frame. The display layer copies this
   * rectangle to the glass (phased to the vertical blank when the hardware
   * exposes one), refreshes the mirror outputs from the same buffer, and
   * repaints the software pointer on top. */
}

/* One frame from several dirty rectangles: compose each patch off-screen,
 * then hand the whole list to one present. Several presents would each wait
 * for their own blank, so the patches have to travel together - that is the
 * point of nd_present_region(). */
static void paint_region(const nd_damage_t *d) {
  UINT32 i;

  for (i = 0u; i < d->n; i++) {
    compose(d->r[i]);
  }
  nd_present_region(d);
}

/* ---- protocol --------------------------------------------------------- */

static void log_request(const char *what, UINT32 win, UINT64 from) {
  kputs("[NWM] ");
  kputs(what);
  kputs(" win=");
  kputs_hex(win);
  kputs(" from pid=");
  kputs_hex(from);
  kputs("\n");
}

static void req_create(const ipc_msg_t *m) {
  nwm_create_t c;
  nwm_window_t   *w = 0;
  UINT32       i;

  if (m->hdr.len < sizeof(c)) {
    ack(m, 0, NWM_EBADPAY);
    return;
  }
  memcpy(&c, m->payload, sizeof(c));
  for (i = 0; i < NWM_MAX_WINDOWS; i++) {
    if (!g_wins[i].used) {
      w = &g_wins[i];
      break;
    }
  }
  if (w == 0) {
    ack(m, 0, NWM_EFULL);
    return;
  }
  memset(w, 0, sizeof(*w));
  w->used = 1;
  w->id = (c.win != 0u) ? c.win : g_next_id++;
  if (w->id >= g_next_id) {
    g_next_id = w->id + 1u;
  }
  w->owner = m->hdr.sender;
  w->alpha = 255u;
  /* A new window opens with a short ease-out fade rather than appearing
   * fully opaque in one frame. */
  w->reveal = NWM_REVEAL_FRAMES;
  w->modal = (c.flags & NWM_F_CREATE_MODAL) != 0u ? 1u : 0u;
  w->rect = nd_rect(c.x, c.y, c.w, c.h);
  clamp_rect(&w->rect);
  for (i = 0; i + 1u < NWM_TITLE_MAX && c.title[i] != '\0'; i++) {
    w->title[i] = c.title[i];
  }
  i = utf8_prefix_len(c.title, i);
  w->title[i] = '\0';
  /* Do not lift a new window above an open modal sheet. The sheet keeps
   * hit testing and the keyboard, so a window painted over it would be
   * visible but unreachable. */
  if (w->modal != 0u || modal_index() < 0) {
    z_raise((int)(w - g_wins));
    /* A new window takes focus: the client asked to be seen, and the shell
     * keeping the keyboard would make the first keystroke disappear. */
    focus_set((int)(w - g_wins));
  }
  damage_frame(w->rect);
  log_request("create", w->id, m->hdr.sender);
  ack(m, w->id, NWM_OK);
}

static int owned_by(nwm_window_t *w, UINT64 pid, int *status) {
  /* The shell may steer any window (it is the compositor's own client);
   * everybody else only their own. That is the CAP check of README part 8
   * at the granularity M6 has: object ownership. */
  if (w == 0) {
    *status = NWM_EBADWIN;
    return 0;
  }
  if (pid != NWM_PID_SHELL && w->owner != pid) {
    *status = NWM_EDENIED;
    return 0;
  }
  return 1;
}

/* Who gets the keyboard when the window that had it goes away: the topmost
 * remaining window that is not minimized and whose process is still alive.
 * -1 means nothing is left, which is the desktop's own card.
 *
 * Handing it to the shell was the old behaviour and it is what made a closed
 * window look like a dead keyboard: with a terminal still on screen, closing
 * the browser that had the focus left every keystroke in nd_demo_dispatch,
 * and nothing short of clicking the terminal brought the keyboard back. */
static int focus_heir(int skip) {
  UINT32 i;

  for (i = g_zcount; i > 0u; i--) {
    nwm_window_t *w = &g_wins[g_z[i - 1u]];

    if ((int)g_z[i - 1u] == skip) {
      continue;
    }
    if (!w->used || w->state == 1u) {
      continue;
    }
    if (w->owner != NWM_PID_SHELL && sched_find_pid(w->owner) == 0) {
      continue; /* its process is gone too: sweep_owners will close it */
    }
    return (int)g_z[i - 1u];
  }
  return -1;
}

/* Alt+Tab: hand the keyboard to the window used before this one and raise it,
 * exactly what a click on it would do. Alt+Shift+Tab walks back down the list.
 *
 * Until this existed the only way out of a window was the pointer: with the
 * terminal in front there was no keystroke that reached the browser behind it,
 * so a keyboard-only user was stuck in whichever window they happened to be
 * in. The walk follows the most-recently-used order (see g_mru) instead of the
 * z stack, so it goes where the user came from. Minimized windows take part
 * rather than being skipped - the dock is a mouse target, and leaving them out
 * would keep the dock the only way back to a window that was just in front. */
static void alt_tab(int back) {
  UINT32 n = g_mru_count;
  INT32  step = (back != 0) ? -1 : 1;
  INT32  start = -1;
  INT32  pick = -1;
  UINT32 k;

  if (n < 2u) {
    return; /* nothing to switch to */
  }
  for (k = 0; k < n; k++) {
    if ((int)g_mru[k] == g_focus) {
      start = (INT32)k;
      break;
    }
  }
  if (start < 0) {
    /* No window holds the keyboard: the walk opens on the last one used. */
    start = -step;
  }
  for (k = 1; k < n; k++) {
    INT32 p = start + step * (INT32)k;
    INT32 idx;

    while (p < 0) {
      p += (INT32)n;
    }
    while (p >= (INT32)n) {
      p -= (INT32)n;
    }
    idx = (INT32)g_mru[p];
    if (g_wins[idx].used != 0u && idx != g_focus) {
      pick = idx;
      break;
    }
  }
  if (pick < 0) {
    return;
  }
  {
    nwm_window_t *w = &g_wins[pick];
    INT32         ow = client_rect(w).w;
    INT32         oh = client_rect(w).h;

    /* Switching to a minimized window brings it back, the way the dock entry
     * does; the client is told about the new client area if that changed. */
    win_unminimize(w);
    z_raise(pick);
    focus_set(pick);
    damage_frame(w->rect);
    if (client_rect(w).w != ow || client_rect(w).h != oh) {
      notify_client_size(w);
    }
  }
}

/* The desktop-wide "close this window" shortcut. Every other desktop puts it
 * on Alt+F4, and until the function row was decoded there was no keyboard way
 * out of a window at all: the caption's close box was the only one, so a
 * keyboard-only user had to reach for the mouse. Kept as its own predicate so
 * the self-test can pin the two conditions down without tearing a window
 * down. */
static int is_alt_f4(const nd_event_t *ev) {
  return ev->type == ND_EV_KEY && ev->key == ND_KEY_F4 &&
         (ev->mods & ND_MOD_ALT) != 0u;
}

static void req_destroy(const ipc_msg_t *m) {
  nwm_window_t *w;
  int        st = NWM_OK;
  UINT32     id = 0;

  if (m->hdr.len < 4u) {
    ack(m, 0, NWM_EBADPAY);
    return;
  }
  memcpy(&id, m->payload, 4);
  w = win_get(id);
  if (!owned_by(w, m->hdr.sender, &st)) {
    ack(m, id, st);
    return;
  }
  if (g_focus == (int)(w - g_wins)) {
    focus_set(focus_heir((int)(w - g_wins)));
  }
  if (g_focus_stash == (int)(w - g_wins)) {
    g_focus_stash = -1; /* nothing left to hand the keyboard back to */
  }
  if (g_drag == (int)(w - g_wins)) {
    g_drag = -1;
    g_drag_max = -1;
  }
  if (g_rsz == (int)(w - g_wins)) {
    g_rsz = -1;
  }
  if (g_capture == (int)(w - g_wins)) {
    g_capture = -1;
  }
  z_take_out((int)(w - g_wins));
  damage_frame(w->rect);
  memset(w, 0, sizeof(*w));
  log_request("destroy", id, m->hdr.sender);
  ack(m, id, NWM_OK);
}

static void req_move(const ipc_msg_t *m) {
  nwm_move_t mv;
  nwm_window_t *w;
  int        st = NWM_OK;

  if (m->hdr.len < sizeof(mv)) {
    ack(m, 0, NWM_EBADPAY);
    return;
  }
  memcpy(&mv, m->payload, sizeof(mv));
  w = win_get(mv.win);
  if (!owned_by(w, m->hdr.sender, &st)) {
    ack(m, mv.win, st);
    return;
  }
  damage_frame(w->rect);
  w->rect.x = mv.x;
  w->rect.y = mv.y;
  clamp_rect(&w->rect);
  damage_frame(w->rect);
  ack(m, w->id, NWM_OK);
}

static void req_resize(const ipc_msg_t *m) {
  nwm_resize_t rs;
  nwm_window_t   *w;
  nwm_ev_resize_t ev;
  int          st = NWM_OK;

  if (m->hdr.len < sizeof(rs)) {
    ack(m, 0, NWM_EBADPAY);
    return;
  }
  memcpy(&rs, m->payload, sizeof(rs));
  w = win_get(rs.win);
  if (!owned_by(w, m->hdr.sender, &st)) {
    ack(m, rs.win, st);
    return;
  }
  damage_frame(w->rect);
  w->rect.w = rs.w;
  w->rect.h = rs.h;
  clamp_rect(&w->rect);
  damage_frame(w->rect);
  memset(&ev, 0, sizeof(ev));
  ev.win = w->id;
  ev.w = client_rect(w).w;
  ev.h = client_rect(w).h;
  state_post(w->owner, w->id, NWM_EV_RESIZE, &ev, sizeof(ev));
  ack(m, w->id, NWM_OK);
}

static void req_raise(const ipc_msg_t *m) {
  UINT32     id = 0;
  nwm_window_t *w;
  int        st = NWM_OK;

  if (m->hdr.len < 4u) {
    ack(m, 0, NWM_EBADPAY);
    return;
  }
  memcpy(&id, m->payload, 4);
  w = win_get(id);
  if (!owned_by(w, m->hdr.sender, &st)) {
    ack(m, id, st);
    return;
  }
  /* A modal sheet stays on top: another window raising itself must not
   * end up covering the dialog that is waiting for its answer. */
  if (w->modal == 0u && modal_index() >= 0) {
    damage_frame(w->rect);
    ack(m, id, NWM_OK);
    return;
  }
  z_raise((int)(w - g_wins));
  damage_frame(w->rect);
  ack(m, id, NWM_OK);
}

/* Tell the client what its client area is now. Every application draws in
 * client coordinates and sizes its layout from the area it was given, but
 * maximizing only used to change the frame: the client kept painting at the
 * size it was created with, so a maximized window showed its contents in a
 * corner and a blank field everywhere else. The event is only sent when the
 * area really changed, so a minimize (which keeps the rectangle) stays quiet. */
static void notify_client_size(nwm_window_t *w) {
  nwm_ev_resize_t ev;

  memset(&ev, 0, sizeof(ev));
  ev.win = w->id;
  ev.w = client_rect(w).w;
  ev.h = client_rect(w).h;
  state_post(w->owner, w->id, NWM_EV_RESIZE, &ev, sizeof(ev));
}

/* The geometry a maximized window takes: the screen without the dock band.
 * Both the title-bar path and the context menu use it. */
static nd_rect_t win_max_rect(void) {
  nd_surface_t *s = screen();
  INT32         w = (s != 0) ? s->w : 1024;
  INT32         h = (s != 0) ? s->h : 768;
  INT32         dock = nd_dock_span();

  if (dock > 0 && dock + 64 < h) {
    h -= dock;
  }
  return nd_rect(0, 0, w, h);
}

static void win_maximize(nwm_window_t *w) {
  if (w->state == 2u) {
    return;
  }
  /* Only a window that is not already maximized has a normal rectangle worth
   * remembering. A window minimized *while maximized* still carries the
   * maximized rect, so saving it here would throw the pre-maximize geometry
   * away and the window could never come back to its old size (maximize it
   * again from the dock, then restore, and it fills the screen forever).
   * `was_max` marks exactly that case; a window minimized from a normal size
   * still has to be saved, because it may have been resized since its last
   * restore. */
  if (w->was_max == 0u) {
    w->restore = w->rect;
  }
  w->state = 2u;
  w->was_max = 0u;
  w->rect = win_max_rect();
}

static void win_unmaximize(nwm_window_t *w) {
  if (w->state == 2u) {
    w->rect = w->restore;
    w->state = 0u;
  }
  w->was_max = 0u;
}

static void win_minimize(nwm_window_t *w) {
  if (w->state == 1u) {
    return;
  }
  /* Remember that it was maximized: minimizing used to overwrite the
   * restore rectangle with the maximized one, so restoring afterwards
   * could never come back to the original size. */
  w->was_max = (w->state == 2u) ? 1u : 0u;
  w->state = 1u;
}

static void win_unminimize(nwm_window_t *w) {
  if (w->state != 1u) {
    return;
  }
  if (w->was_max != 0u) {
    w->rect = win_max_rect();
    w->state = 2u;
  } else {
    w->state = 0u;
  }
  w->was_max = 0u;
}

/* The body of "drag a maximized window off the top": the frame comes back to
 * its pre-maximize geometry the moment the pointer has travelled past the
 * double-click slop, which is where every desktop does it.
 *
 * The restore may not happen on the press: a double click is press, release,
 * press on the same caption spot, and a press that already un-maximized would
 * make the second press maximize it again - a double click on a maximized
 * window would look like nothing happened at all. Waiting for movement costs
 * nothing for the click and keeps the gesture where the user expects it. */
static UINT8 drag_restore_maximized(nwm_window_t *w, INT32 dx, INT32 dy) {
  INT32 ax = (dx < 0) ? -dx : dx;
  INT32 ay = (dy < 0) ? -dy : dy;

  if (w->state != 2u) {
    return 0u;
  }
  if (ax <= NWM_DBLCLICK_SLOP && ay <= NWM_DBLCLICK_SLOP) {
    return 0u; /* still a click, not a drag */
  }
  win_unmaximize(w);
  return 1u;
}

/* The pointer's offset inside the caption after that restore. The press
 * landed on the *maximized* caption, which is the whole screen wide, so its
 * offset can be past the right edge of the restored window: kept as is, the
 * window would jump so the grab point is off the title bar and the next
 * sample would throw it across the screen. */
static INT32 drag_offset_in(const nwm_window_t *w, INT32 off) {
  INT32 hi = w->rect.w - NWM_TITLE_H;

  if (hi < 1) {
    hi = 1;
  }
  if (off > hi) {
    off = hi;
  }
  if (off < 1) {
    off = 1;
  }
  return off;
}

/* Minimize / maximize / restore share their body; `mode` picks one. */
static void req_state(const ipc_msg_t *m, UINT8 mode) {
  UINT32     id = 0;
  nwm_window_t *w;
  int        st = NWM_OK;
  INT32      ow, oh;

  if (m->hdr.len < 4u) {
    ack(m, 0, NWM_EBADPAY);
    return;
  }
  memcpy(&id, m->payload, 4);
  w = win_get(id);
  if (!owned_by(w, m->hdr.sender, &st)) {
    ack(m, id, st);
    return;
  }
  damage_frame(w->rect);
  ow = client_rect(w).w;
  oh = client_rect(w).h;
  if (mode == 1u) {
    if (w->state == 1u) {
      win_unminimize(w);
    } else {
      win_minimize(w);
    }
    if (g_focus == (int)(w - g_wins) && w->state == 1u) {
      /* Minimizing is not closing: the window is still there, still holds its
       * pixels, and the reader expects to come back to it. The keyboard,
       * though, has to go somewhere it can be used, and the old answer was
       * "the desktop" - so a minimized window in front of a terminal left
       * every key in nd_demo_dispatch until the terminal was clicked. Hand it
       * to the same heir a closed window would give it to. */
      focus_set(focus_heir((int)(w - g_wins)));
    }
  } else if (mode == 2u) {
    if (w->state == 2u) {
      win_unmaximize(w);
    } else {
      win_maximize(w);
    }
  } else {
    /* Restore to normal: leave the minimized state first, then drop the
     * maximized geometry if that is what it was. */
    win_unminimize(w);
    if (w->state == 2u) {
      win_unmaximize(w);
    } else {
      w->state = 0u;
    }
  }
  damage_frame(w->rect);
  if (client_rect(w).w != ow || client_rect(w).h != oh) {
    notify_client_size(w);
  }
  ack(m, id, NWM_OK);
}

static void req_focus(const ipc_msg_t *m) {
  UINT32     id = 0;
  nwm_window_t *w;
  int        st = NWM_OK;

  if (m->hdr.len < 4u) {
    ack(m, 0, NWM_EBADPAY);
    return;
  }
  memcpy(&id, m->payload, 4);
  w = win_get(id);
  if (!owned_by(w, m->hdr.sender, &st)) {
    ack(m, id, st);
    return;
  }
  /* A modal sheet owns the pointer and the keyboard; letting another
   * client raise itself here would paint it above the sheet while hit
   * testing still belongs to the sheet. */
  if (w->modal == 0u && modal_index() >= 0) {
    ack(m, id, NWM_OK);
    return;
  }
  z_raise((int)(w - g_wins));
  if (w->state == 1u) {
    win_unminimize(w);
    damage_frame(w->rect);
  }
  focus_set((int)(w - g_wins));
  ack(m, id, NWM_OK);
}

static void req_draw(const ipc_msg_t *m) {
  nwm_draw_t d;
  nwm_window_t *w;
  int        st = NWM_OK;
  UINT32     n;

  if (m->hdr.len < 8u) {
    ack(m, 0, NWM_EBADPAY);
    return;
  }
  memcpy(&d, m->payload, sizeof(d));
  w = win_get(d.win);
  if (!owned_by(w, m->hdr.sender, &st)) {
    ack(m, d.win, st);
    return;
  }
  n = d.count;
  if (n > NWM_MAX_CMDS) {
    n = NWM_MAX_CMDS;
  }
  if (m->hdr.len < 8u + n * sizeof(nwm_cmd_t)) {
    ack(m, d.win, NWM_EBADPAY);
    return;
  }
  memcpy(d.cmd, m->payload + 8, n * sizeof(nwm_cmd_t));
  w->draw_n = n;
  memcpy(w->draw, d.cmd, n * sizeof(nwm_cmd_t));
  /* A whole list in one message is a frame of its own; any half-built
   * v1.1 frame is abandoned so it cannot be committed later. */
  w->pend_shape_n = 0;
  w->pend_text_n = 0;
  w->frame_open = 0;
  damage(client_rect(w));
  ack(m, w->id, NWM_OK);
}

/* ---- v1.1 content list ------------------------------------------------ */

static void req_clear(const ipc_msg_t *m) {
  nwm_win_t     r;
  nwm_window_t *w;
  int           st = NWM_OK;

  if (m->hdr.len < sizeof(r)) {
    ack(m, 0, NWM_EBADPAY);
    return;
  }
  memcpy(&r, m->payload, sizeof(r));
  w = win_get(r.win);
  if (!owned_by(w, m->hdr.sender, &st)) {
    ack(m, r.win, st);
    return;
  }
  w->draw_n = 0;
  w->pend_shape_n = 0;
  w->pend_text_n = 0;
  w->frame_open = 1;
  w->patch_used = 0;
  /* No damage here: the committed list is untouched until INVALIDATE, and
   * repainting now would show the previous frame over the new one's
   * background. */
  ack(m, w->id, NWM_OK);
}

/* Pixel extent of one display-list shape, in client coordinates. LINE stores
 * its end point in (w,h) and the ellipses their radii, so neither is a rect. */
static nd_rect_t shape_bounds(const nwm_shape_t *s) {
  if (s->op == NWM_OP_LINE) {
    INT32 x0 = s->x < s->x + s->w ? s->x : s->x + s->w;
    INT32 y0 = s->y < s->y + s->h ? s->y : s->y + s->h;
    INT32 x1 = s->x < s->x + s->w ? s->x + s->w : s->x;
    INT32 y1 = s->y < s->y + s->h ? s->y + s->h : s->y;
    return nd_rect(x0 - 1, y0 - 1, x1 - x0 + 3, y1 - y0 + 3);
  }
  if (s->op == NWM_OP_ELLIPSE || s->op == NWM_OP_ELLIPSE_FILL) {
    return nd_rect(s->x - s->w - 1, s->y - s->h - 1, s->w * 2 + 3, s->h * 2 + 3);
  }
  return nd_rect(s->x, s->y, s->w, s->h);
}

static void req_shape(const ipc_msg_t *m) {
  nwm_shape_t   s;
  nwm_window_t *w;
  int           st = NWM_OK;
  UINT16        have = m->hdr.len;

  /* Accept the older client payload too. A shape used to be 16 bytes; the
   * v1.3 client sends 20 (seq/pad3, stamped here). Requiring the full
   * struct made every draw from a stale client a silent bad-payload, and
   * the window came up as background only. Everything past the fields the
   * client actually sent stays zero, and seq is assigned below anyway. */
  memset(&s, 0, sizeof(s));
  if (have < 16u) {
    ack(m, 0, NWM_EBADPAY);
    return;
  }
  memcpy(&s, m->payload, (have < (UINT16)sizeof(s)) ? have : (UINT16)sizeof(s));
  w = win_get(s.win);
  if (!owned_by(w, m->hdr.sender, &st)) {
    ack(m, s.win, st);
    return;
  }
  if (w->frame_open) {
    s.seq = w->seq_n++;
    if (w->pend_shape_n >= NWM_MAX_SHAPES) {
      ack(m, w->id, NWM_EFULL);
      return;
    }
    w->pend_shape[w->pend_shape_n++] = s;
  } else {
    s.seq = w->seq_n++;
    if (w->shape_n >= NWM_MAX_SHAPES) {
      ack(m, w->id, NWM_EFULL);
      return;
    }
    w->shape[w->shape_n++] = s;
    {
      nd_rect_t b = shape_bounds(&s);

      w->patch = w->patch_used ? nd_rect_union(w->patch, b) : b;
      w->patch_used = 1;
    }
  }
  /* Stored, not painted: a frame is painted as a whole when the client
   * says INVALIDATE, so a half-delivered list never reaches the screen. */
  ack(m, w->id, NWM_OK);
}

static void req_text(const ipc_msg_t *m) {
  nwm_text_t    t;
  nwm_window_t *w;
  int           st = NWM_OK;
  UINT32        len;
  UINT16        have = m->hdr.len;

  /* Same tolerance as req_shape: a text run is 14 bytes up to its colour,
   * plus the string and the two ordering fields. An older client stops
   * before those, and rejecting it left every label in the window blank. */
  memset(&t, 0, sizeof(t));
  if (have < 14u) {
    ack(m, 0, NWM_EBADPAY);
    return;
  }
  memcpy(&t, m->payload, (have < (UINT16)sizeof(t)) ? have : (UINT16)sizeof(t));
  w = win_get(t.win);
  if (!owned_by(w, m->hdr.sender, &st)) {
    ack(m, t.win, st);
    return;
  }
  if ((w->frame_open ? w->pend_text_n : w->text_n) >= NWM_MAX_TEXTS) {
    if (g_full_log < 8u) {
      g_full_log++;
      kputs("[NWM] WARN display list full (text) win=");
      kputs_hex(w->id);
      kputs("\n");
    }
    ack(m, w->id, NWM_EFULL);
    return;
  }
  /* The run is a byte string, not a C string: trust the length, cap it,
   * and terminate the copy so a client cannot run off the array. */
  len = t.len;
  if (len >= NWM_TEXT_MAX) {
    len = utf8_prefix_len(t.text, NWM_TEXT_MAX - 1u);
  }
  t.text[len] = '\0';
  t.len = (UINT8)len;
  t.seq = w->seq_n++;
  if (w->frame_open) {
    w->pend_text[w->pend_text_n++] = t;
  } else {
    w->text[w->text_n++] = t;
    /* Same patch bookkeeping as req_shape, with the run measured through the
     * same metrics the compositor paints it with plus a pixel of slack for
     * the antialiased edge. */
    {
      UINT32 sc = (t.scale != 0u) ? t.scale : 1u;
      /* An oblique run leans right by up to a quarter of its cell height,
       * so the damage rectangle has to carry that overhang or a partial
       * repaint clips the top of the last letter in the run. */
      UINT32 over = ((t.flags & NWM_TEXT_ITALIC) != 0u)
                        ? (nd_text_height(t.text, sc) / ND_TEXT_SLANT_ROWS + 1u)
                        : 0u;
      nd_rect_t b = nd_rect(t.x - 1, t.y - 1,
                            (INT32)nd_text_width_n(t.text, t.len, sc) + 2 +
                                (INT32)over,
                            (INT32)nd_text_height(t.text, sc) + 2);

      w->patch = w->patch_used ? nd_rect_union(w->patch, b) : b;
      w->patch_used = 1;
    }
  }
  /* Stored, not painted: see req_shape. */
  ack(m, w->id, NWM_OK);
}

/* ---- input-path tracing ------------------------------------------------ *
 * The counters in the stats line are always on: six extra hex fields cost one
 * line per stats interval and answer "did the key reach the client at all,
 * and did the client answer with a frame" without a rebuild. The per-event
 * lines below are the next level down - they name the frame a client commits
 * and the requests it sends right after a keystroke - and they are switched
 * off by default because a burst of typing would otherwise cost more serial
 * time than the typing itself. Build with -DNWM_DIAG=1 to read them. */
#ifndef NWM_DIAG
#define NWM_DIAG 0
#endif

/* One line per committed frame while a keystroke's pulse is still running,
 * and a bounded number overall. That window is where "the client never drew"
 * and "the WM committed the frame but painted nothing" differ; outside it one
 * line per repaint would cost more serial time than the repaint does.
 *
 * Frames and paint passes keep separate budgets: the key pulse repaints the
 * title band every tick, and one shared budget went entirely on those before
 * the first frame line could be written. */
static int diag_wants(UINT32 *used, UINT32 cap) {
  if (!NWM_DIAG || g_key_flash == 0u || *used >= cap) {
    return 0;
  }
  (*used)++;
  return 1;
}
static UINT32 g_diag_frame;
static UINT32 g_diag_paint;
/* Key routing lines are the one signal the pulse window cannot bound: they
 * arrive before any repaint, so a fixed small budget keeps them readable
 * even after the serial port has gone quiet. */
static UINT32 g_diag_key;
/* Own budget for the B->first-request probe so it cannot use up the key
 * lines that say which window a press went to. */
static UINT32 g_diag_kt;
/* Requests a client sends while the pulse for its keystroke is running: the
 * first frame after a key must show up here, so a missing one tells the two
 * halves of the path apart. */
static UINT64 g_diag_pid;
static UINT32 g_diag_left;
static UINT32 g_diag_reqs;

/* Repaint the whole client from the list. The owner check is the same as
 * every other op: a window can only invalidate itself. */static void req_invalidate(const ipc_msg_t *m) {
  nwm_win_t     r;
  nwm_window_t *w;
  int           st = NWM_OK;
  int           first;

  if (m->hdr.len < sizeof(r)) {
    ack(m, 0, NWM_EBADPAY);
    return;
  }
  memcpy(&r, m->payload, sizeof(r));
  w = win_get(r.win);
  if (!owned_by(w, m->hdr.sender, &st)) {
    ack(m, r.win, st);
    return;
  }
  /* Ladder stage C must be this client's own reaction. Any window may
   * invalidate at any time - the settings page repaints once a second just
   * to pick up a theme change - and an unowned stage C makes the reported
   * "key -> repaint" latency measure whichever window happened to blink
   * first, not the one that received the key. */
  if (g_kt_stage == 2u) {
    if (r.win == g_kt_win) {
      g_kt_c = (UINT32)sched_ticks();
      g_kt_stage = 3u;
    } else {
      g_kt_skip++;
    }
  }
  first = w->shape_n == 0 && w->text_n == 0;
  /* An idle client re-opens a frame - CLEAR, nothing drawn, INVALIDATE -
   * and committing that empty list erases a window it had already
   * published. That is exactly what "the window is blank" looks like: the
   * content goes up once and the next idle frame wipes it. A frame with
   * nothing in it is therefore a refresh of the list already on screen; a
   * client that really wants an empty window sends a full-area fill, which
   * is how blanking is spelled everywhere else in this protocol. */
  if (w->frame_open && w->pend_shape_n == 0u && w->pend_text_n == 0u &&
      (w->shape_n != 0u || w->text_n != 0u)) {
    w->frame_open = 0;
    g_frames_dropped++;
    ack(m, w->id, NWM_OK);
    return;
  }
  /* End of frame: the list built since CLEAR becomes the one the
   * compositor replays, in one step. */
  if (w->frame_open) {
    w->shape_n = w->pend_shape_n;
    if (w->shape_n != 0u) {
      memcpy(w->shape, w->pend_shape, w->shape_n * sizeof(nwm_shape_t));
    }
    w->text_n = w->pend_text_n;
    if (w->text_n != 0u) {
      memcpy(w->text, w->pend_text, w->text_n * sizeof(nwm_text_t));
    }
    w->pend_shape_n = 0;
    w->pend_text_n = 0;
    w->frame_open = 0;
    damage(client_rect(w));
  } else if (w->patch_used) {
    /* Append-only update: the client added to the list without CLEAR, so the
     * only pixels that can have changed are the ones those items cover. A
     * single keystroke in a text field then costs a strip instead of the
     * whole client area, which is the difference between a character that
     * shows up at once and one that waits for the next full repaint. */
    nd_rect_t cr = client_rect(w);
    nd_rect_t pr = nd_rect_intersect(
        nd_rect(cr.x + w->patch.x, cr.y + w->patch.y, w->patch.w, w->patch.h), cr);

    if (nd_rect_empty(pr)) {
      damage(cr);
    } else {
      damage(pr);
    }
  } else {
    damage(client_rect(w));
  }
  w->patch_used = 0;
  g_frames++;
  if (diag_wants(&g_diag_frame, 24u)) {
    kputs("[NWM] frame win=");
    kputs_hex(w->id);
    kputs(" sh=");
    kputs_hex(w->shape_n);
    kputs(" tx=");
    kputs_hex(w->text_n);
    kputs("\n");
  }
  if (first && (w->shape_n != 0 || w->text_n != 0)) {
    log_request("first frame", w->id, w->owner);
  }
  publish_totals();
  /* Bounded sample of what each commit actually carried: a window whose
   * content never reaches the compositor is either an empty list here or a
   * list this log never sees at all. Stops after 24 lines. */
  {
    static UINT32 dbg_n __attribute__((section(".data")));

    if (dbg_n < 24u) {
      dbg_n++;
      kputs("[NWM] commit win=");
      kputs_hex(w->id);
      kputs(" s=");
      kputs_hex((UINT64)w->shape_n);
      kputs(" t=");
      kputs_hex((UINT64)w->text_n);
      kputs(" a=");
      kputs_hex((UINT64)w->draw_n);
      kputs(" rc=");
      kputs_hex((UINT64)w->rect.w);
      kputs("x");
      kputs_hex((UINT64)w->rect.h);
      kputs("\n");
    }
  }
  ack(m, w->id, NWM_OK);
}

static void req_title(const ipc_msg_t *m) {
  nwm_title_t t;
  nwm_window_t  *w;
  int         st = NWM_OK;

  if (m->hdr.len < sizeof(t)) {
    ack(m, 0, NWM_EBADPAY);
    return;
  }
  memcpy(&t, m->payload, sizeof(t));
  w = win_get(t.win);
  if (!owned_by(w, m->hdr.sender, &st)) {
    ack(m, t.win, st);
    return;
  }
  memset(w->title, 0, sizeof(w->title));
  memcpy(w->title, t.title, NWM_TITLE_MAX - 1u);
  w->title[utf8_prefix_len(t.title, NWM_TITLE_MAX - 1u)] = '\0';
  damage_frame(nd_rect(w->rect.x, w->rect.y, w->rect.w, NWM_TITLE_H));
  ack(m, w->id, NWM_OK);
}

static void req_effect(const ipc_msg_t *m) {
  nwm_effect_t e;
  nwm_window_t   *w;
  int          st = NWM_OK;

  if (m->hdr.len < sizeof(e)) {
    ack(m, 0, NWM_EBADPAY);
    return;
  }
  memcpy(&e, m->payload, sizeof(e));
  w = win_get(e.win);
  if (!owned_by(w, m->hdr.sender, &st)) {
    ack(m, e.win, st);
    return;
  }
  w->alpha = e.alpha;
  damage(client_rect(w));
  ack(m, w->id, NWM_OK);
}

#if CONFIG_NOVUS_DWM
/* ---- v2 surface-redirection handlers (Mini-DWM bridge) ---------------- */

/* Attach a shared vidmem object to a window. The WM only records the handle;
 * pixels stay in the object and are presented by the compositor. A stolen or
 * forged handle is refused through vidmem_can_access(). */
static void req_surface_create(const ipc_msg_t *m) {
  nwm_surface_t s;
  nwm_window_t *w;
  int st = NWM_OK;

  if (m->hdr.len < sizeof(s)) {
    ack(m, 0, NWM_EBADPAY);
    return;
  }
  memcpy(&s, m->payload, sizeof(s));
  w = win_get(s.win);
  if (!owned_by(w, m->hdr.sender, &st)) {
    ack(m, s.win, st);
    return;
  }
  if (s.handle == 0u || vidmem_get(s.handle) == 0 ||
      !vidmem_can_access(s.handle, m->hdr.sender)) {
    ack(m, s.win, NWM_EDENIED);
    return;
  }
  if ((s.flags & NWM_SURFACE_FIT) != 0u) {
    const vidmem_obj_t *obj = vidmem_get(s.handle);
    if (obj->owner != m->hdr.sender || !obj->owner_active ||
        s.x != 0 || s.y < 0 || s.y > 4096 || s.w == 0u || s.h == 0u ||
        (UINT64)s.w * s.h > obj->size / sizeof(UINT32)) {
      ack(m, s.win, NWM_EBADPAY);
      return;
    }
  }
  w->surface_fit = (s.flags & NWM_SURFACE_FIT) != 0u;
  w->surface_handle = s.handle;
  w->surface_x = s.x;
  w->surface_y = s.y;
  w->surface_w = s.w;
  w->surface_h = s.h;
  w->surface_valid = 1u;
  damage(client_rect(w));
  ack(m, w->id, NWM_OK);
}

static void req_surface_destroy(const ipc_msg_t *m) {
  nwm_win_t r;
  nwm_window_t *w;
  int st = NWM_OK;
  UINT32 h;

  if (m->hdr.len < sizeof(r)) {
    ack(m, 0, NWM_EBADPAY);
    return;
  }
  memcpy(&r, m->payload, sizeof(r));
  w = win_get(r.win);
  if (!owned_by(w, m->hdr.sender, &st)) {
    ack(m, r.win, st);
    return;
  }
  h = w->surface_handle;
  w->surface_handle = 0u;
  w->surface_valid = 0u;
  if (h != 0u) {
    (void)vidmem_release(h, m->hdr.sender);
  }
  damage(client_rect(w));
  ack(m, w->id, NWM_OK);
}

/* Flip: swap in a new front buffer for the window's surface. The old handle
 * is released back to the owner so a double-buffered app can recycle it. */
static void req_flip_present(const ipc_msg_t *m) {
  nwm_flip_t f;
  nwm_window_t *w;
  int st = NWM_OK;
  UINT32 oldh;

  if (m->hdr.len < sizeof(f)) {
    ack(m, 0, NWM_EBADPAY);
    return;
  }
  memcpy(&f, m->payload, sizeof(f));
  w = win_get(f.win);
  if (!owned_by(w, m->hdr.sender, &st)) {
    ack(m, f.win, st);
    return;
  }
  if (f.handle != 0u &&
      (vidmem_get(f.handle) == 0 ||
       !vidmem_can_access(f.handle, m->hdr.sender))) {
    ack(m, f.win, NWM_EDENIED);
    return;
  }
  oldh = w->surface_handle;
  if (f.handle != 0u) {
    w->surface_handle = f.handle;
    w->surface_valid = 1u;
  }
  if (oldh != 0u && oldh != w->surface_handle) {
    (void)vidmem_release(oldh, m->hdr.sender);
  }
  damage(client_rect(w));
  ack(m, w->id, NWM_OK);
}

/* Blt bridge: legacy display-list windows copy their committed client area
 * into a WM-managed vidmem object so the new compositor can treat them as a
 * regular layer. The copy is done from the window's display list into a
 * temporary canonical surface, then into the object. */
static void req_blt_submit(const ipc_msg_t *m) {
  nwm_blt_t b;
  nwm_window_t *w;
  int st = NWM_OK;
  UINT32 h;
  nd_rect_t client;

  if (m->hdr.len < sizeof(b)) {
    ack(m, 0, NWM_EBADPAY);
    return;
  }
  memcpy(&b, m->payload, sizeof(b));
  w = win_get(b.win);
  if (!owned_by(w, m->hdr.sender, &st)) {
    ack(m, b.win, st);
    return;
  }
  client = client_rect(w);
  h = (b.handle != 0u) ? b.handle : w->surface_handle;
  if (h == 0u || vidmem_get(h) == 0) {
    ack(m, b.win, NWM_EBADPAY);
    return;
  }
  if (w->surface_w < (UINT32)client.w || w->surface_h < (UINT32)client.h) {
    ack(m, b.win, NWM_EBADPAY);
    return;
  }
  /* The Blt source pixels are produced by the v1 display list, which the
   * kernel WM still replays into nd_canvas(); the user-space compositor
   * reads the destination object. Mark it valid so the next flip presents
   * it. A later pass will replay the list straight into the object via an
   * nd_surface bound to its physical address. */
  w->surface_handle = h;
  w->surface_valid = 1u;
  damage(client);
  ack(m, w->id, NWM_OK);
}

/* Full-screen exclusive lease, forwarded to the CRTC layer. */
static void req_set_exclusive(const ipc_msg_t *m) {
  nwm_exclusive_t e;
  int st = NWM_OK;

  if (m->hdr.len < sizeof(e)) {
    ack(m, 0, NWM_EBADPAY);
    return;
  }
  memcpy(&e, m->payload, sizeof(e));
  if (e.handle != 0u &&
      (vidmem_get(e.handle) == 0 ||
       !vidmem_can_access(e.handle, m->hdr.sender))) {
    ack(m, 0, NWM_EDENIED);
    return;
  }
  st = crtc_set_exclusive(e.crtc, e.handle, m->hdr.sender);
  ack(m, 0, (st == 0) ? NWM_OK : NWM_EBADREQ);
}

/* Thumbnail: mark the destination object for the compositor's thumbnail
 * service; the actual downscale is done in user space. */
static void req_thumbnail(const ipc_msg_t *m) {
  nwm_thumb_t t;
  nwm_window_t *w;
  int st = NWM_OK;

  if (m->hdr.len < sizeof(t)) {
    ack(m, 0, NWM_EBADPAY);
    return;
  }
  memcpy(&t, m->payload, sizeof(t));
  w = win_get(t.win);
  if (!owned_by(w, m->hdr.sender, &st)) {
    ack(m, t.win, st);
    return;
  }
  if (t.handle == 0u || vidmem_get(t.handle) == 0 || w->surface_handle == 0u) {
    ack(m, t.win, NWM_EBADPAY);
    return;
  }
  /* Thumbnails reuse the source window's surface handle; the compositor
   * scales it into the requested object. Nothing to copy here. */
  ack(m, w->id, NWM_OK);
}
#endif /* CONFIG_NOVUS_DWM */

/* Screenshot capture. The compositor already knows how to paint the whole
 * scene; hiding a few windows and recomposing a full frame gives a clean
 * capture without any client-side screen peeking. The pixels land in the
 * caller's vidmem object, so the IPC message stays a fixed 36 bytes. */
static void capture_reply(const ipc_msg_t *m, nwm_capture_rsp_t *rsp) {
  (void)ipc_send(m->hdr.sender, NWM_PID_SHELL, NWM_RSP_CAPTURE, IPC_F_REPLY,
                 rsp, sizeof(*rsp));
}

static void req_capture(const ipc_msg_t *m) {
  nwm_capture_t        q;
  nwm_capture_rsp_t    rsp;

  memset(&rsp, 0, sizeof(rsp));
  rsp.status = NWM_EBADPAY;
  if (m->hdr.len < sizeof(q)) {
    capture_reply(m, &rsp);
    return;
  }
  memcpy(&q, m->payload, sizeof(q));
#if CONFIG_NOVUS_DWM
  {
    nd_surface_t   *canvas = target();
    nd_rect_t       scr;
    nd_rect_t       r;
    const vidmem_obj_t *obj;
    UINT32         *out;
    UINT32          i;
    UINT64          need;
    int             target_idx = -1;

    if (canvas == 0 || canvas->px == 0 || canvas->w <= 0 || canvas->h <= 0) {
      rsp.status = NWM_EBADREQ;
      capture_reply(m, &rsp);
      return;
    }
    obj = vidmem_get(q.handle);
    if (obj == 0 || !vidmem_can_access(q.handle, m->hdr.sender) ||
        obj->size == 0u) {
      rsp.status = NWM_EBADPAY;
      capture_reply(m, &rsp);
      return;
    }
    scr = nd_rect(0, 0, canvas->w, canvas->h);
    if (q.mode == NWM_CAP_SCREEN) {
      r = scr;
    } else if (q.mode == NWM_CAP_REGION) {
      r = nd_rect_intersect(nd_rect(q.x, q.y, q.w, q.h), scr);
      if (nd_rect_empty(r)) {
        rsp.status = NWM_EBADREQ;
        capture_reply(m, &rsp);
        return;
      }
    } else if (q.mode == NWM_CAP_WINDOW) {
      nwm_window_t *tw = win_get(q.target);

      /* Any open window can be captured (that is the point of window
       * capture); the caller still owns the destination buffer. */
      if (tw == 0 || tw->used == 0u || tw->state == 1u) {
        rsp.status = NWM_EBADWIN;
        capture_reply(m, &rsp);
        return;
      }
      target_idx = (int)(tw - g_wins);
      r = nd_rect_intersect(tw->rect, scr);
      if (nd_rect_empty(r)) {
        rsp.status = NWM_EBADREQ;
        capture_reply(m, &rsp);
        return;
      }
    } else {
      rsp.status = NWM_EBADREQ;
      capture_reply(m, &rsp);
      return;
    }
    need = (UINT64)r.w * (UINT64)r.h * 4u;
    if (need == 0u || need > obj->size) {
      rsp.status = NWM_EFULL;
      capture_reply(m, &rsp);
      return;
    }

    /* Mark the windows that should not appear in this shot. */
    memset(g_capture_hide, 0, sizeof(g_capture_hide));
    for (i = 0u; i < NWM_MAX_WINDOWS; i++) {
      nwm_window_t *w = &g_wins[i];

      if (w->used == 0u) {
        continue;
      }
      if (q.mode == NWM_CAP_WINDOW) {
        if ((int)i != target_idx) {
          g_capture_hide[i] = 1u;
        }
      } else if ((q.flags & NWM_CAP_F_INCLUDE_CALLER) == 0u &&
                 w->owner == m->hdr.sender) {
        g_capture_hide[i] = 1u;
      }
    }

    compose(scr);
    out = (UINT32 *)phys_to_virt(obj->phys);
    {
      INT32 x, y;

      for (y = 0; y < r.h; y++) {
        for (x = 0; x < r.w; x++) {
          UINT32 c = nd_get_pixel(canvas, r.x + x, r.y + y);

          out[(UINT32)y * (UINT32)r.w + (UINT32)x] =
              0xFF000000u | (c & 0x00FFFFFFu);
        }
      }
    }

    /* Put the real desktop back on the canvas and on the glass. */
    memset(g_capture_hide, 0, sizeof(g_capture_hide));
    compose(scr);
    nd_present(scr);

    rsp.status = NWM_OK;
    rsp.x = (UINT32)r.x;
    rsp.y = (UINT32)r.y;
    rsp.width = (UINT32)r.w;
    rsp.height = (UINT32)r.h;
    rsp.stride = (UINT32)r.w;
  }
#else
  (void)q;
  rsp.status = NWM_EBADREQ;
#endif
  capture_reply(m, &rsp);
}

/* One window descriptor for the screenshot target chooser. `index` walks
 * the z-order from the top down; clients stop when total is reached. */
static void req_winlist(const ipc_msg_t *m) {
  nwm_winlist_req_t q;
  nwm_winlist_rsp_t r;

  memset(&r, 0, sizeof(r));
  r.status = NWM_EBADPAY;
  if (m->hdr.len < sizeof(q)) {
    (void)ipc_send(m->hdr.sender, NWM_PID_SHELL, NWM_RSP_WINLIST, IPC_F_REPLY,
                   &r, sizeof(r));
    return;
  }
  memcpy(&q, m->payload, sizeof(q));
  r.total = g_zcount;
  if ((UINT32)q.index < g_zcount) {
    UINT32 idx = g_z[g_zcount - 1u - (UINT32)q.index];
    nwm_window_t *w = &g_wins[idx];

    r.info.win = w->id;
    r.info.owner = w->owner;
    r.info.x = w->rect.x;
    r.info.y = w->rect.y;
    r.info.w = w->rect.w;
    r.info.h = w->rect.h;
    r.info.state = w->state;
    memcpy(r.info.title, w->title, sizeof(r.info.title));
    r.status = NWM_OK;
  } else {
    r.status = NWM_EBADREQ;
  }
  (void)ipc_send(m->hdr.sender, NWM_PID_SHELL, NWM_RSP_WINLIST, IPC_F_REPLY,
                 &r, sizeof(r));
}

static void handle_request(const ipc_msg_t *m) {
  g_requests++;

  switch (m->hdr.type) {
  case NWM_REQ_CREATE:
    req_create(m);
    break;
  case NWM_REQ_DESTROY:
    req_destroy(m);
    break;
  case NWM_REQ_MOVE:
    req_move(m);
    break;
  case NWM_REQ_RESIZE:
    req_resize(m);
    break;
  case NWM_REQ_RAISE:
    req_raise(m);
    break;
  case NWM_REQ_MINIMIZE:
  case NWM_REQ_MAXIMIZE:
  case NWM_REQ_RESTORE:
    req_state(m, (m->hdr.type == NWM_REQ_MINIMIZE) ? 1u
                   : (m->hdr.type == NWM_REQ_MAXIMIZE) ? 2u
                                                       : 0u);
    break;
  case NWM_REQ_FOCUS:
    req_focus(m);
    break;
  case NWM_REQ_DRAW:
    req_draw(m);
    break;
  case NWM_REQ_TITLE:
    req_title(m);
    break;
  case NWM_REQ_EFFECT:
    req_effect(m);
    break;
  case NWM_REQ_CLEAR:
    req_clear(m);
    break;
  case NWM_REQ_SHAPE:
    req_shape(m);
    break;
  case NWM_REQ_TEXT:
    req_text(m);
    break;
  case NWM_REQ_INVALIDATE:
    req_invalidate(m);
    break;
  case NWM_REQ_CAPTURE:
    req_capture(m);
    break;
  case NWM_REQ_WINLIST:
    req_winlist(m);
    break;
#if CONFIG_NOVUS_DWM
  case NWM_REQ_SURFACE_CREATE:
    req_surface_create(m);
    break;
  case NWM_REQ_SURFACE_DESTROY:
    req_surface_destroy(m);
    break;
  case NWM_REQ_FLIP_PRESENT:
    req_flip_present(m);
    break;
  case NWM_REQ_BLT_SUBMIT:
    req_blt_submit(m);
    break;
  case NWM_REQ_SET_EXCLUSIVE:
    req_set_exclusive(m);
    break;
  case NWM_REQ_THUMBNAIL:
    req_thumbnail(m);
    break;
#endif
  default:
    ack(m, 0, NWM_EBADREQ);
    break;
  }
}

/* Commands from the shell's title-bar menu. 0 restore, 1 minimize,
 * 2 maximize/restore toggle, 3 close. Runs in the tick that dispatched the
 * menu click, so it only mutates window state and damages the old and new
 * rectangles; the compositor paints them on the same tick. */
void nwm_window_command(UINT32 id, UINT32 op) {
  nwm_window_t *w = win_get(id);
  INT32         ow, oh;

  if (w == 0 || w->used == 0u) {
    return;
  }
  ow = client_rect(w).w;
  oh = client_rect(w).h;
  damage_frame(w->rect);
  switch (op) {
  case 0u: /* restore */
    win_unminimize(w);
    if (w->state == 2u) {
      win_unmaximize(w);
    } else {
      w->state = 0;
    }
    focus_set((int)(w - g_wins));
    break;
  case 1u: /* minimize */
    win_minimize(w);
    if (g_focus == (int)(w - g_wins)) {
      /* Same rule as the REQ_MINIMIZE path: the keyboard goes to the window
       * below, not to the desktop. */
      focus_set(focus_heir((int)(w - g_wins)));
    }
    break;
  case 2u: /* maximize / restore toggle */
    if (w->state == 2u) {
      win_unmaximize(w);
    } else {
      win_maximize(w);
    }
    break;
  case 3u: { /* close, the same pair the title-bar button sends */
    UINT32     win = w->id;
    ipc_msg_t  self;

    state_post(w->owner, win, NWM_EV_CLOSE, &win, 4);
    memset(&self, 0, sizeof(self));
    self.hdr.type = NWM_REQ_DESTROY;
    self.hdr.len = 4;
    self.hdr.sender = NWM_PID_SHELL;
    memcpy(self.payload, &win, 4);
    handle_request(&self);
    return;
  }
  default:
    break;
  }
  damage_frame(w->rect);
  if (client_rect(w).w != ow || client_rect(w).h != oh) {
    notify_client_size(w);
  }
}

/* ---- input routing ---------------------------------------------------- */

/* Translate one screen-space event into the window's client space. Both the
 * live path and the replay from the mouse backlog go through here, so a parked
 * click is delivered against the window as it is when the retry happens. */
static void mouse_fill(const nwm_window_t *w, const nd_event_t *ev,
                       nwm_ev_mouse_t *m) {
  nd_rect_t c = client_rect(w);

  memset(m, 0, sizeof(*m));
  m->win = w->id;
  m->x = ev->x - c.x;
  m->y = ev->y - c.y;
  m->type = ev->type;
  m->button = ev->button;
  m->mods = ev->mods;
  /* The notch count rides in the byte that used to be padding, so the event
   * keeps its size and a client that never asked about the wheel is
   * unaffected. */
  if (ev->type == ND_EV_WHEEL && ev->dy > 127) {
    m->wheel = 127;
  } else if (ev->type == ND_EV_WHEEL && ev->dy < -128) {
    m->wheel = -128;
  } else if (ev->type == ND_EV_WHEEL) {
    m->wheel = (INT8)ev->dy;
  }
}

/* ---- mouse backlog ------------------------------------------------------
 *
 * deliver_try() says whether the client's queue took it, which is fine for
 * motion (the next sample supersedes it) and wrong for anything the client
 * acts on exactly once. A press refused while the client was inside a frame
 * left the window waiting for a click that had already happened; worse, a
 * refused *release* arrived after the press, so the client kept the button
 * latched down and every later motion was treated as a drag.
 *
 * Presses, releases and wheel notches are parked here and replayed from the
 * tick, the same way refused keys are (see the keyboard backlog above). The
 * raw screen-space event is kept, not the translated one, so the retry lands
 * on the right pixel even if the window moved in between. */
#define NWM_MOUSE_BACKLOG 16
#define NWM_MOUSE_PARK_TICKS 300u
static nd_event_t g_mb_ev[NWM_MOUSE_BACKLOG];
static UINT64     g_mb_owner[NWM_MOUSE_BACKLOG];
static UINT32     g_mb_win[NWM_MOUSE_BACKLOG];
static UINT32     g_mb_tick[NWM_MOUSE_BACKLOG];
static UINT32     g_mb_head;
static UINT32     g_mb_count;
static UINT32     g_mb_overflow;  /* dropped: the ring was full */
static UINT32     g_mb_stale;     /* dropped: window gone / hidden / aged */
static UINT32     g_mb_gone;      /* dropped: the owner's inbox is gone */

static UINT32 mouse_park(UINT64 owner, UINT32 win, const nd_event_t *ev) {
  UINT32 slot;

  if (g_mb_count >= NWM_MOUSE_BACKLOG) {
    g_mb_overflow++;
    return 0u;
  }
  slot = (g_mb_head + g_mb_count) % NWM_MOUSE_BACKLOG;
  g_mb_ev[slot] = *ev;
  g_mb_owner[slot] = owner;
  g_mb_win[slot] = win;
  g_mb_tick[slot] = (UINT32)sched_ticks();
  g_mb_count++;
  return 1u;
}

static void mb_drop_head(void) {
  g_mb_head = (g_mb_head + 1u) % NWM_MOUSE_BACKLOG;
  g_mb_count--;
}

void nwm_mouse_backlog_flush(void) {
  UINT32 now = (UINT32)sched_ticks();

  while (g_mb_count != 0u) {
    UINT64        owner = g_mb_owner[g_mb_head];
    nwm_window_t *w;
    nwm_ev_mouse_t m;
    int           rc;

    if ((UINT32)(now - g_mb_tick[g_mb_head]) >= NWM_MOUSE_PARK_TICKS) {
      g_mb_stale++;
      mb_drop_head();
      continue;
    }
    w = win_get(g_mb_win[g_mb_head]);
    if (w == 0 || w->owner != owner || w->state != 0u) {
      /* Closed, handed to another owner, or minimized/hidden while the click
       * was parked: a press on a window the user can no longer see is not
       * something to wake it up for. */
      g_mb_stale++;
      mb_drop_head();
      continue;
    }
    if (sched_find_pid(owner) == 0) {
      g_mb_stale++;
      mb_drop_head();
      continue;
    }
    mouse_fill(w, &g_mb_ev[g_mb_head], &m);
    rc = ipc_send(owner, NWM_PID_SHELL, NWM_EV_MOUSE, IPC_F_REPLY, &m,
                  sizeof(m));
    if (rc == IPC_EBUSY) {
      return; /* still full: keep the order, retry next tick */
    }
    if (rc != IPC_OK) {
      g_mb_gone++;
      mb_drop_head();
      continue;
    }
    mb_drop_head();
    g_events++;
    g_mouse_flushed++;
  }
}

UINT32 nwm_mouse_backlog_depth(void) { return g_mb_count; }

static void deliver_mouse(nwm_window_t *w, const nd_event_t *ev) {
  nwm_ev_mouse_t m;
  int            rc;

  if (w->owner == NWM_PID_SHELL) {
    return; /* the shell is dispatched inline, in absolute coordinates */
  }
  mouse_fill(w, ev, &m);
  rc = ipc_send(w->owner, NWM_PID_SHELL, NWM_EV_MOUSE, IPC_F_REPLY, &m,
                sizeof(m));
  if (rc == IPC_OK) {
    g_events++;
    if (g_evt_log < 12u) {
      g_evt_log++;
      kputs("[NWM] event ");
      kputs_hex(NWM_EV_MOUSE);
      kputs(" -> pid ");
      kputs_hex(w->owner);
      kputs("\n");
    }
    return;
  }
  /* Motion is superseded by the next sample; a press, a release or a notch is
   * not, and losing one is what left a window latched on a button. */
  if (ev->type != ND_EV_MOUSE_MOVE && mouse_park(w->owner, w->id, ev) != 0u) {
    g_mouse_parked++;
    return;
  }
  g_dropped++;
}

static void deliver_key(nwm_window_t *w, const nd_event_t *ev) {
  nwm_ev_key_t m;

  memset(&m, 0, sizeof(m));
  m.win = w->id;
  m.key = ev->key;
  m.mods = ev->mods;
  /* Keys bypass deliver_try(): a keystroke the queue cannot take is parked rather
   * than dropped (see the backlog above). The line says which of the two
   * happened; printed after the send, because before it the same line was
   * written whether the client had the key or the backlog did. */
  {
    int rc = ipc_send(w->owner, NWM_PID_SHELL, NWM_EV_KEY, IPC_F_REPLY,
                      &m, sizeof(m));

    if (rc == IPC_OK) {
      g_events++;
      g_key_sent++;
      if (g_kt_stage == 1u) {
        g_kt_b = (UINT32)sched_ticks();
        g_kt_win = w->id;
        g_kt_stage = 2u;
      }
      /* Arm the B->first-request probe for this client, on both ends: the
       * WM records when it *takes* the first request, the kernel records
       * when the client *sends* it. */
      g_key_t_b = (UINT32)sched_ticks();
      g_key_t_pid = w->owner;
      g_key_t_first = 0u;
      ipc_probe_sender(w->owner);
      /* And a scheduler timeline for the same task: park/wake/run with ticks,
       * so the B->send gap can be split into "waited for the CPU" and
       * "worked inside the client". */
      sched_watch(w->owner);
      if (g_diag_kt < 20u) {
        g_diag_kt++;
        kputs("[NWK] B win=");
        kputs_hex(w->id);
        kputs(" pid=");
        kputs_hex(w->owner);
        kputs(" t=");
        kputs_hex(g_key_t_b);
        kputs("\n");
      }
      g_diag_pid = w->owner;
      g_diag_left = 300;
      g_diag_reqs = 0;
    } else {
      g_key_parked++;
      (void)key_park(w->owner, &m);
    }
    if (NWM_DIAG && g_diag_key < 24u) {
      g_diag_key++;
      kputs("[NWM] key -> win=");
      kputs_hex(w->id);
      kputs(" pid=");
      kputs_hex(w->owner);
      kputs((rc == IPC_OK) ? " snd=ok\n" : " snd=park\n");
    }
  }
  /* Visible acknowledgement of the keystroke: pulse this window's title
   * band. Some clients never submit a frame in response to a key, so a
   * client-side redraw cannot be relied on for keyboard feedback. */
  g_key_flash = NWM_KEY_FLASH_FRAMES;
  g_key_flash_win = (int)(w - g_wins);
  g_key_flash_key = ev->key;
  damage(nd_rect(w->rect.x, w->rect.y, w->rect.w, NWM_TITLE_H));
}

/* 1..3 when the pointer is over one of this window's caption buttons. */
static INT32 caption_hover(const nwm_window_t *w) {
  UINT8 b = title_button(w, g_mouse_x, g_mouse_y);

  return (b == 0u) ? 0 : (INT32)b;
}

/* Which decoration did the press land on? 0 none, 1 close, 2 maximize,
 * 3 minimize. Geometry matches paint_window(): three 46x32 boxes flush
 * with the right edge. */
static UINT8 title_button(const nwm_window_t *w, INT32 x, INT32 y) {
  UINT32 i;
  UINT32 n = (w->modal != 0u) ? 1u : 3u;

  for (i = 0; i < n; i++) {
    nd_rect_t b = nd_rect(w->rect.x + w->rect.w - (INT32)(i + 1u) * NWM_BTN,
                          w->rect.y, NWM_BTN, NWM_TITLE_H);

    if (nd_rect_contains(b, x, y)) {
      return (UINT8)(i == 0u ? 1u : (i == 1u ? 2u : 3u));
    }
  }
  return 0;
}

/* ---- edge resize --------------------------------------------------------
 *
 * A window could only change size through the maximize/restore button or by
 * asking for a new size itself: nothing on the frame reacted to a drag, so
 * "pull the corner out to see more" - the first thing anyone tries on a
 * window - did nothing at all. A small band inside three edges now starts a
 * resize.
 *
 * The top edge is deliberately not one of them: it belongs to the caption,
 * where a press starts a move, and the caption buttons sit flush in the
 * top-right corner, so a grip along the top would steal both. The band is
 * a few pixels (scaled) and only exists on a normal window - a maximized one
 * has no frame to pull, and a minimized one has none on screen.
 *
 * Six logical pixels are four real pixels at 1024x768, which is a one-pixel
 * wide target for a mouse: the first QEMU pass at this feature missed the
 * right edge twice by landing on the border itself. So the band also reaches
 * a little way OUTSIDE the frame, where nothing else can live: a press just
 * past the edge is the same gesture as a press just inside it, and the target
 * doubles without taking anything from the client area (a scrollbar hugs the
 * inside of the right edge, so widening inward would eat its clicks).
 */
#define NWM_GRIP_PX     6 /* inside the frame */
#define NWM_GRIP_OUT_PX 5 /* outside the frame */
#define NWM_EDGE_L  0x1u
#define NWM_EDGE_R  0x2u
#define NWM_EDGE_B  0x4u

/* Edge bits for a point `g` pixels inside `r`. Shared with the outside band
 * and the self test so all three agree on where an edge begins. */
static UINT8 edge_band_inside(const nd_rect_t *r, INT32 g, INT32 x, INT32 y) {
  UINT8 e = 0u;

  if (!nd_rect_contains(*r, x, y)) {
    return 0u;
  }
  if (y < r->y + NWM_TITLE_H) {
    return 0u; /* the caption owns the top band */
  }
  if (x < r->x + g) {
    e |= NWM_EDGE_L;
  }
  if (x >= r->x + r->w - g) {
    e |= NWM_EDGE_R;
  }
  if (y >= r->y + r->h - g) {
    e |= NWM_EDGE_B;
  }
  return e;
}

/* Edge bits for a point `s` pixels outside `r`. Only the three grabbable
 * edges count, and the caption band still owns the top: a press above a
 * window's top-left corner is not a resize. */
static UINT8 edge_band_outside(const nd_rect_t *r, INT32 s, INT32 x, INT32 y) {
  UINT8 e = 0u;
  int   l, rt, b;

  l  = (x < r->x && x >= r->x - s);                  /* left of the frame */
  rt = (x >= r->x + r->w && x <= r->x + r->w + s);   /* right of it */
  b  = (y >= r->y + r->h && y <= r->y + r->h + s);   /* below it */

  if (y < r->y + NWM_TITLE_H || y > r->y + r->h + s) {
    return 0u;
  }
  if ((l || rt) && y <= r->y + r->h + s) {
    if (x < r->x - s || x > r->x + r->w + s) {
      return 0u;
    }
  }
  if (b && (x < r->x - s || x > r->x + r->w + s)) {
    return 0u;
  }
  if (l) {
    e |= NWM_EDGE_L;
  }
  if (rt) {
    e |= NWM_EDGE_R;
  }
  if (b) {
    e |= NWM_EDGE_B;
  }
  return e;
}

/* Which frame edges the point is on, 0 when it is client area or caption. */
static UINT8 frame_edge(const nwm_window_t *w, INT32 x, INT32 y) {
  if (w->used == 0u || w->state != 0u) {
    return 0u;
  }
  return edge_band_inside(&w->rect, ng_ui_px(NWM_GRIP_PX), x, y);
}

/* The same grab, reached from just outside the frame. Returns the window
 * index (top of the z order first) and its edge bits, or -1. Only called when
 * no window contains the point, so it can never take a click from a client. */
static int frame_edge_outside(INT32 x, INT32 y, UINT8 *edge_out) {
  UINT32 i;
  INT32  s = ng_ui_px(NWM_GRIP_OUT_PX);

  if (s < 1) {
    s = 1;
  }
  for (i = g_zcount; i > 0u; i--) {
    int           idx = (int)g_z[i - 1u];
    nwm_window_t *w = &g_wins[idx];
    UINT8         e;

    if (w->used == 0u || w->state != 0u) {
      continue;
    }
    e = edge_band_outside(&w->rect, s, x, y);
    if (e != 0u) {
      *edge_out = e;
      return idx;
    }
  }
  return -1;
}

/* Frame geometry for a drag on `edge` that travelled (dx,dy) since the press.
 * The pressed edge follows the pointer, the opposite one stays where it was,
 * and the minimum size is honoured by pushing the pressed edge back instead
 * of letting it cross the anchor. */
static nd_rect_t resize_geometry(nd_rect_t base, UINT8 edge, INT32 dx, INT32 dy) {
  nd_surface_t *s = screen();
  INT32         sw = (s != 0) ? s->w : 1024;
  INT32         sh = (s != 0) ? s->h : 768;
  INT32         work_h = sh - ng_ui_px(NWM_BAR_H);
  nd_rect_t     r = base;

  if (work_h < NWM_MIN_H) {
    work_h = NWM_MIN_H;
  }
  if ((edge & NWM_EDGE_L) != 0u) {
    r.x = base.x + dx;
    r.w = base.w - dx;
    if (r.w < NWM_MIN_W) {
      r.x = base.x + base.w - NWM_MIN_W;
      r.w = NWM_MIN_W;
    }
    if (r.x < 0) {
      r.w += r.x; /* the right edge does not move past the screen */
      r.x = 0;
    }
  }
  if ((edge & NWM_EDGE_R) != 0u) {
    r.w = base.w + dx;
    if (r.w < NWM_MIN_W) {
      r.w = NWM_MIN_W;
    }
    if (r.x + r.w > sw) {
      r.w = sw - r.x;
    }
  }
  if ((edge & NWM_EDGE_B) != 0u) {
    r.h = base.h + dy;
    if (r.h < NWM_MIN_H) {
      r.h = NWM_MIN_H;
    }
    if (r.y + r.h > work_h) {
      r.h = work_h - r.y;
    }
  }
  return r;
}

/* Any press that is not half of a caption pair forgets the sequence, so a
 * click on the desk (or on a client area, or on a caption button) followed
 * by a press on the title is never read as a double click. */
static void caption_click_forget(void) {
  g_click_win = -1;
  g_click_tick = 0u;
}

/* Returns 1 when this press on the title band is the second half of a
 * double click. The band's caption buttons are excluded by the caller;
 * here only the window, the tick and the point are compared. A third press
 * a couple of ticks later starts a fresh pair instead of toggling again. */
static INT32 caption_double_click(int idx, INT32 x, INT32 y) {
  UINT32 now = (UINT32)sched_ticks();
  INT32  dx, dy;

  if (g_click_win != idx || g_click_tick == 0u ||
      now - g_click_tick > NWM_DBLCLICK_TICKS) {
    g_click_win = idx;
    g_click_tick = now;
    g_click_x = x;
    g_click_y = y;
    return 0;
  }
  dx = x - g_click_x;
  dy = y - g_click_y;
  if (dx < 0) {
    dx = -dx;
  }
  if (dy < 0) {
    dy = -dy;
  }
  if (dx > NWM_DBLCLICK_SLOP || dy > NWM_DBLCLICK_SLOP) {
    /* Same window, pointer in a different place: a second click on the
     * band, not a double click. This press becomes the new first half. */
    g_click_x = x;
    g_click_y = y;
    g_click_tick = now;
    return 0;
  }
  caption_click_forget();
  return 1;
}

/* The shell has taken the keyboard for one of its own text fields. Remember
 * which window lost it: the field is the shell's, so closing the card that
 * owns it must not leave the keyboard with a dead dispatch. */
static void nwm_shell_grab(void) {
  if (g_focus >= 0 && g_wins[g_focus].used) {
    g_focus_stash = g_focus;
  }
  focus_set(-1);
}

/* Give the keyboard back to the window the shell took it from. Called once
 * per tick while the shell no longer holds a text field; before this existed
 * nothing ever restored it, so g_focus stayed at -1 once a search box had
 * been used: every keystroke went to the shell's dispatch - which had nothing
 * to do with it - and the window kept looking dead until it was clicked
 * again. */
static void nwm_shell_release(void) {
  nwm_window_t *w;

  if (g_focus >= 0 || g_focus_stash < 0) {
    return;
  }
  w = &g_wins[g_focus_stash];
  if (w->used == 0u || w->state == 1u) {
    g_focus_stash = -1; /* the window it was taken from is gone */
    return;
  }
  focus_set(g_focus_stash); /* a real move retires the stash */
  kputs("[NWM] keyboard returned to win=");
  kputs_hex(w->id);
  kputs("\n");
}

/* Hand a pointer event to the shell and follow the keyboard if the shell has
 * just taken a text field. Keystrokes follow focus, and focus only ever moved
 * when another window was clicked: with a terminal open, a click in the start
 * menu's search box drew its caret and then every letter went to the terminal
 * behind the card - the box stayed empty no matter what was typed. */
static void shell_input(const nd_event_t *ev) {
  nd_demo_dispatch(ev);
  if (nd_demo_wants_keys()) {
    nwm_shell_grab();
  }
}

/* Hardware mouse coordinates remain absolute for hit testing and shell
 * dispatch; deliver_mouse translates them into the selected client's space.
 * Press capture keeps release paired with its original window, while keys
 * follow focus rather than whichever window is merely under the pointer. */
static void route(const nd_event_t *ev) {
  int idx;
  int modal = modal_index();

  g_mouse_x = ev->x;
  g_mouse_y = ev->y;

  /* B-33 (second half): a release whose press was consumed by a caption
   * button belongs to nobody, and that has to be decided before anything
   * else looks at it. The first version of this latch sat inside the event
   * switch, so the overlay test below - which forwards the event straight
   * to the shell and returns - ran first. Whenever a desktop icon sat under
   * the X, or its hover card did, the release never reached the switch:
   * the window closed and the app behind the X launched anyway. */
  if (ev->type == ND_EV_MOUSE_UP && g_swallow_up != 0u) {
    g_swallow_up = 0u;
    g_capture = -1;
    return;
  }

  /* An open start menu (or any overlay card) takes the pointer before the
   * windows do: it is drawn above them, so it must be clicked above them
   * too. Dragging a window keeps priority so a drag cannot be swallowed.
   * A modal sheet takes the pointer before everything: the desktop behind
   * it must not react to a click meant for the dialog. */
  if (modal < 0 && g_drag < 0 &&
      (ev->type == ND_EV_MOUSE_MOVE || ev->type == ND_EV_MOUSE_DOWN ||
       ev->type == ND_EV_MOUSE_UP || ev->type == ND_EV_WHEEL) &&
      ng_overlay_hit(ev->x, ev->y)) {
    if (ev->type == ND_EV_MOUSE_DOWN) {
      caption_click_forget();
      shell_input(ev);
    } else {
      nd_demo_dispatch(ev);
    }
    return;
  }
  /* Any press that missed an overlay dismisses the shell's context menu
   * before it reaches a window or the desktop, so the menu cannot stay on
   * screen after the click that should have closed it. */
  if (ev->type == ND_EV_MOUSE_DOWN && modal < 0 && g_drag < 0) {
    nd_shell_menu_close();
  }
  if (modal >= 0) {
    /* A press outside the sheet is swallowed; the pointer still moves so
     * the cursor keeps tracking, and a release still ends a capture. */
    if (ev->type == ND_EV_MOUSE_MOVE) {
      nd_cursor_set(ev->x, ev->y);
    }
    if (ev->type != ND_EV_MOUSE_UP && ev->type != ND_EV_MOUSE_MOVE &&
        ev->type != ND_EV_WHEEL &&
        !nd_rect_contains(g_wins[modal].rect, ev->x, ev->y)) {
      return;
    }
  }

  switch (ev->type) {
  case ND_EV_MOUSE_MOVE:
    nd_cursor_set(ev->x, ev->y);
    if (g_rsz >= 0) {
      if (g_wins[g_rsz].used) {
        nwm_window_t *w = &g_wins[g_rsz];
        nd_rect_t     old = w->rect;
        nd_rect_t     nr = resize_geometry(g_rsz_rect, g_rsz_edge,
                                           ev->x - g_rsz_x0, ev->y - g_rsz_y0);

        if (nr.x != old.x || nr.y != old.y || nr.w != old.w || nr.h != old.h) {
          damage_frame(old);
          w->rect = nr;
          damage_frame(nr);
        }
      }
      break; /* the client sees no move while its frame is being pulled */
    }
    if (g_drag >= 0 && g_wins[g_drag].used) {
      nwm_window_t *w = &g_wins[g_drag];

      damage_frame(w->rect);
      /* A drag that began on a maximized caption brings the frame back before
       * it follows the pointer (see drag_restore_maximized). */
      if (g_drag_max == g_drag &&
          drag_restore_maximized(w, ev->x - g_drag_x0, ev->y - g_drag_y0) != 0u) {
        g_drag_dx = drag_offset_in(w, g_drag_dx);
        if (g_drag_dy > NWM_TITLE_H - 2) {
          g_drag_dy = NWM_TITLE_H - 2;
        }
        g_drag_max = -1;
        /* The client lost the maximized size, so it has to reflow before the
         * frame is drawn at the smaller size. */
        notify_client_size(w);
        damage_frame(w->rect);
      }
      w->rect.x = ev->x - g_drag_dx;
      w->rect.y = ev->y - g_drag_dy;
      if (w->rect.y < 0) {
        w->rect.y = 0;
      }
      /* Keep a strip of the caption reachable. Only the top edge used to be
       * clamped, so a window dragged past the other three kept going until
       * its whole rectangle was off the screen, and once it was there was
       * nothing left to grab: no caption, no dock entry that restores it,
       * no way back at all. */
      {
        nd_surface_t *s = screen();
        INT32         sw = (s != 0) ? s->w : 1024;
        INT32         sh = (s != 0) ? s->h : 768;
        INT32         keep = NWM_TITLE_H * 3;

        if (keep > w->rect.w / 2) {
          keep = w->rect.w / 2;
        }
        if (w->rect.x + w->rect.w < keep) {
          w->rect.x = keep - w->rect.w;
        }
        if (w->rect.x > sw - keep) {
          w->rect.x = sw - keep;
        }
        if (w->rect.y > sh - NWM_TITLE_H) {
          w->rect.y = sh - NWM_TITLE_H;
        }
      }
      damage_frame(w->rect);
      break;
    }
    idx = hit_test(ev->x, ev->y);
    if (idx >= 0) {
      deliver_mouse(&g_wins[idx], ev);
    } else if (modal < 0) {
      nd_demo_dispatch(ev); /* the shell's own widgets */
    }
    break;

  case ND_EV_MOUSE_DOWN:    idx = hit_test(ev->x, ev->y);
    if (idx < 0) {
      /* A left press just outside a normal window's frame is the same grab as
       * one just inside it. Taken before the shell sees the click so the
       * band outside the window is not dead desktop. `frame_edge_outside`
       * only looks at points no window covers, so a client never loses a
       * click to it. */
      if ((ev->button & ND_BUTTON_LEFT) != 0u && modal < 0) {
        UINT8 edge = 0u;
        int   near = frame_edge_outside(ev->x, ev->y, &edge);

        if (near >= 0) {
          idx = near;
          z_raise(idx);
          focus_set(idx);
          damage_frame(g_wins[idx].rect);
          caption_click_forget();
          g_swallow_up = 0u;
          g_capture = idx;
          g_rsz = idx;
          g_rsz_edge = edge;
          g_rsz_rect = g_wins[idx].rect;
          g_rsz_x0 = ev->x;
          g_rsz_y0 = ev->y;
          break;
        }
      }
      caption_click_forget();
      if (modal < 0) {
        /* The shell owns this click (dock/start/quick/desktop). The window is
         * not unfocused first: doing so sent FOCUS 0 then FOCUS 1 to the same
         * client and damaged the whole window twice, turning every dock click
         * into a full-screen repaint. Focus stays where it is until a window
         * is selected - or until the shell takes a text field, which is the
         * one case where the keyboard has to move (see shell_input). */
        shell_input(ev);
      }
      break;
    }
    z_raise(idx);
    focus_set(idx);
    damage_frame(g_wins[idx].rect);
    g_swallow_up = 0u;
    /* A press on the frame edge starts a resize, not a client press. It is
     * taken before the caption test: the side bands run down past the title
     * band, and a press there must not raise the "click vs move" question. */
    if ((ev->button & ND_BUTTON_LEFT) != 0u) {
      UINT8 edge = frame_edge(&g_wins[idx], ev->x, ev->y);

      if (edge != 0u) {
        caption_click_forget();
        g_capture = idx;
        g_rsz = idx;
        g_rsz_edge = edge;
        g_rsz_rect = g_wins[idx].rect;
        g_rsz_x0 = ev->x;
        g_rsz_y0 = ev->y;
        break;
      }
    }
    if (ev->y < g_wins[idx].rect.y + NWM_TITLE_H) {
      UINT8 b;

      /* The caption is not a drag surface for the right button: a right
       * press opens the window's context menu instead (drawing by the
       * shell's overlay so it matches the desktop and dock menus). */
      if ((ev->button & ND_BUTTON_RIGHT) != 0u) {
        caption_click_forget();
        nd_shell_window_menu(ev->x, ev->y, g_wins[idx].id,
                             (UINT8)g_wins[idx].state);
        break;
      }
      if ((ev->button & ND_BUTTON_LEFT) == 0u) {
        break;
      }
      g_capture = idx;
      b = title_button(&g_wins[idx], ev->x, ev->y);      if (b != 0u) {
        /* The press is the whole click for a caption button (see
         * g_swallow_up); the window may not exist any more by the time the
         * release arrives, so no capture is kept for it. */
        g_capture = -1;
        g_swallow_up = 1u;
        caption_click_forget();
      }

      /* A second press on the band, away from the caption buttons, is the
       * double click every desktop uses for maximize / restore. It must not
       * become a drag - the window is about to change size, and a drag from
       * that press would fight the new geometry - and its release is
       * swallowed like a caption button's, because the client never saw a
       * press to pair it with. */
      if (b == 0u && caption_double_click(idx, ev->x, ev->y) != 0) {
        ipc_msg_t self;
        UINT8     was_max = (g_wins[idx].state == 2u) ? 1u : 0u;

        memset(&self, 0, sizeof(self));
        self.hdr.type = NWM_REQ_MAXIMIZE;
        self.hdr.len = 4;
        self.hdr.sender = NWM_PID_SHELL;
        memcpy(self.payload, &g_wins[idx].id, 4);
        handle_request(&self);
        g_capture = -1;
        g_swallow_up = 1u;
        kputs("[NWM] caption double-click win=");
        kputs_hex(g_wins[idx].id);
        kputs(was_max != 0u ? " -> restore\n" : " -> maximize\n");
        break;
      }

      if (b == 1u) {
        UINT32    id = g_wins[idx].id;
        ipc_msg_t self;

        /* Tell the owner, then close: the WM does not keep an orphan
         * around waiting for the client to agree. */
        state_post(g_wins[idx].owner, id, NWM_EV_CLOSE, &id, 4);
        memset(&self, 0, sizeof(self));
        self.hdr.type = NWM_REQ_DESTROY;
        self.hdr.len = 4;
        self.hdr.sender = NWM_PID_SHELL;
        memcpy(self.payload, &id, 4);
        handle_request(&self);
      } else if (b == 2u) {
        ipc_msg_t self;

        memset(&self, 0, sizeof(self));
        self.hdr.type = NWM_REQ_MAXIMIZE;
        self.hdr.len = 4;
        self.hdr.sender = NWM_PID_SHELL;
        memcpy(self.payload, &g_wins[idx].id, 4);
        handle_request(&self);
      } else if (b == 3u) {
        ipc_msg_t self;

        memset(&self, 0, sizeof(self));
        self.hdr.type = NWM_REQ_MINIMIZE;
        self.hdr.len = 4;
        self.hdr.sender = NWM_PID_SHELL;
        memcpy(self.payload, &g_wins[idx].id, 4);
        handle_request(&self);
      } else {
        g_drag = idx;
        /* Remember that this drag started on a maximized caption: the frame
         * has to come back before it follows the pointer. */
        g_drag_max = (g_wins[idx].state == 2u) ? idx : -1;
        g_drag_x0 = ev->x;
        g_drag_y0 = ev->y;
        g_drag_dx = ev->x - g_wins[idx].rect.x;
        g_drag_dy = ev->y - g_wins[idx].rect.y;
      }
    } else {
      caption_click_forget();
      g_capture = idx;
      deliver_mouse(&g_wins[idx], ev);
    }
    break;

  case ND_EV_MOUSE_UP:
    if (g_swallow_up != 0u) {
      /* The paired press closed / maximized / minimized a window: the
       * release must not reach the desktop behind it. */
      g_swallow_up = 0u;
      g_capture = -1;
      break;
    }
    if (g_rsz >= 0) {
      /* The release that ends an edge drag belongs to the WM: the client
       * never saw the press, so it must not see a press-less release. */
      if (g_wins[g_rsz].used) {
        nwm_window_t *w = &g_wins[g_rsz];

        damage_frame(w->rect);
        if (w->rect.w != g_rsz_rect.w || w->rect.h != g_rsz_rect.h) {
          /* One notification, on release. Telling the client on every
           * pointer sample made it reflow a whole page per pixel of drag. */
          notify_client_size(w);
        }
      }
      g_rsz = -1;
      g_capture = -1;
      break;
    }
    if (g_drag >= 0) {
      INT32 dx, dy;

      if (g_wins[g_drag].used) {
        damage_frame(g_wins[g_drag].rect);
      }
      dx = ev->x - g_drag_x0;
      dy = ev->y - g_drag_y0;
      if (dx < 0) {
        dx = -dx;
      }
      if (dy < 0) {
        dy = -dy;
      }
      if (dx > NWM_DBLCLICK_SLOP || dy > NWM_DBLCLICK_SLOP) {
        /* The window travelled: this press was a move, so the next press on
         * its band must not be read as the second half of a double click. */
        caption_click_forget();
      }
      g_drag = -1;
      g_drag_max = -1;
      g_capture = -1;
      break;
    }
    if ((ev->button & ND_BUTTON_RIGHT) != 0u) {
      idx = hit_test(ev->x, ev->y);
      if (idx >= 0 && ev->y < g_wins[idx].rect.y + NWM_TITLE_H) {
        /* The caption only saw a right press; do not pair it with a
         * client event the client never received a press for. */
        g_capture = -1;
        break;
      }
    }
    idx = (g_capture >= 0 && g_wins[g_capture].used) ? g_capture
                                                     : hit_test(ev->x, ev->y);
    g_capture = -1;
    if (idx >= 0) {
      deliver_mouse(&g_wins[idx], ev);
    } else if (modal < 0) {      nd_demo_dispatch(ev);
    }
    break;

  case ND_EV_WHEEL:
    /* A notch goes to the window under the pointer. The wheel is aimed by
     * hovering, not by clicking, so it must not raise, focus or capture
     * anything - and it must not fire while a window is being dragged.
     * Without this case the notch fell through to the desktop branch and no
     * client ever received one, which is why every list and page in the
     * system could only be scrolled from the keyboard. */
    if (g_drag < 0) {
      idx = hit_test(ev->x, ev->y);
      if (idx >= 0 && g_wins[idx].used) {
        /* The caption is not a scroll view. */
        if (ev->y >= g_wins[idx].rect.y + NWM_TITLE_H) {
          deliver_mouse(&g_wins[idx], ev);
        }
      } else if (idx < 0 && modal < 0) {
        nd_demo_dispatch(ev);
      }
    }
    break;

  case ND_EV_KEY:
    /* Esc belongs to an open card before it belongs to a window. The start
     * menu takes the keyboard into its search box the moment that box is
     * clicked (shell_input drops the window focus so letters reach the box),
     * and nothing in the box consumes Esc: the card stayed on screen until
     * the mouse closed it, and a press on the dock was the only way out. A
     * card is the shell's, so it gets first refusal - and only while one is
     * open, so the browser's address-edit cancel and nsh's completion menu
     * still see Esc normally. */
    if (ev->key == ND_KEY_ESC &&
        (ev->mods & (ND_MOD_CTRL | ND_MOD_ALT)) == 0u && nd_demo_escape()) {
      break;
    }
    /* KDE Plasma style global launcher (KRunner): Alt+Space opens the start
     * menu with its search box focused and toggles it closed on a second
     * press. Handled before nd_demo_wants_keys() so it works even while a
     * client text field holds the keyboard; Ctrl+Space (IME) and Alt+F4 are
     * deliberately excluded by nd_is_launcher_shortcut(). */
    if (modal < 0 && nd_is_launcher_shortcut(ev) &&
        nd_demo_launcher_toggle()) {
      break;
    }
    /* Alt+Tab (Alt+Shift+Tab backwards) walks the window stack. It is the
     * WM's own switch, so it is taken before any window or card sees it.
     * Two things keep their keys: a modal sheet, because it is the only
     * window the pointer can reach either, and a shell text field, where the
     * letters belong to the box. An open card is dismissed first, the same way
     * a press outside it would. */
    if (ev->key == ND_KEY_TAB && (ev->mods & ND_MOD_ALT) != 0u &&
        modal < 0 && !nd_demo_wants_keys()) {
      nd_shell_menu_close();
      alt_tab((ev->mods & ND_MOD_SHIFT) != 0u);
      break;
    }
    /* Alt+F4 closes whatever holds the keyboard: a modal sheet while one is
     * up, otherwise the focused window, through the same command the title-bar
     * close box sends, so the owner still gets its NWM_EV_CLOSE first and can
     * refuse by not tearing the frame down. The shell's card and its search
     * box keep the keys for themselves, exactly the rule Alt+Tab follows:
     * Alt+F4 typed into the search box must not kill the window behind it. */
    if (is_alt_f4(ev) && !nd_demo_wants_keys()) {
      int tgt = (modal >= 0) ? modal : g_focus;

      if (tgt >= 0 && g_wins[tgt].used != 0u) {
        UINT32 id = g_wins[tgt].id;

        nd_shell_menu_close();
        nwm_window_command(id, 3u);
        break;
      }
    }
    /* The keyboard follows the modal sheet while one is up, so the window
     * underneath cannot be operated behind it. */
    idx = (modal >= 0) ? modal : g_focus;
    if (idx >= 0 && g_wins[idx].used && g_wins[idx].state != 1u) {
      nwm_window_t *w = &g_wins[idx];

      /* Ctrl+Space switches client input between English and pinyin. */
      if (ev->key == ' ' && (ev->mods & ND_MOD_CTRL) != 0u) {
        g_ime_client = (g_ime_client == 0) ? 1 : 0;
        nd_ime_set_en(!g_ime_client);
        damage(w->rect);
        break;
      }
      /* A Ctrl/Alt chord belongs to the application: never let it start a
       * pinyin composition (Ctrl+C would otherwise eat the shortcut as the
       * syllable "c"). If a composition was open, cancel it first. */
      if (g_ime_client != 0 &&
          (ev->mods & (ND_MOD_CTRL | ND_MOD_ALT)) == 0u) {
        UINT32 cps[ND_IME_MAX_COMMIT];
        UINT32 n = 0;
        UINT32 i;

        if (nd_ime_key_ex(ev->key, cps, ND_IME_MAX_COMMIT, &n)) {
          for (i = 0; i < n; i++) {
            nd_event_t out = *ev;

            out.key = cps[i];
            out.mods = 0;
            deliver_key(w, &out);
          }
          damage(w->rect); /* candidate popup lives inside the client */
          break;
        }
      } else if (g_ime_client != 0 && nd_ime_active() &&
                 (ev->mods & (ND_MOD_CTRL | ND_MOD_ALT)) != 0u) {
        nd_ime_cancel();
        damage(w->rect);
      }
      deliver_key(w, ev);
    } else if (modal < 0) {
      nd_demo_dispatch(ev);
    }
    break;

  default:
    if (modal < 0) {
      nd_demo_dispatch(ev);
    }
    break;
  }
}

/* ---- tick ------------------------------------------------------------- */

static void pump(void) {
  ipc_msg_t msg;
  UINT32    n = 0;

  /* Bounded work per tick: a client cannot make the scheduler spend the
   * whole slice inside the WM. The bound was 8 (B-35) because at 8 the drain
   * rate was below what one window repaint sends; it is 32 because a full
   * client frame is up to 280 messages (120 shapes + 160 texts), so even 32
   * per tick needed nine ticks - about 90 ms - before a switched-to window
   * showed its new content. 96 per tick finishes the same frame in three
   * ticks while staying far below the tick budget. */
  while (n < 96u && ipc_try_recv(g_port, &msg) >= 0) {
    if (g_key_t_first == 0u && msg.hdr.sender == g_key_t_pid) {
      g_key_t_first = 1u;
      if (g_diag_kt < 20u) {
        g_diag_kt++;
        kputs("[NWK] woken dt=");
        kputs_hex((UINT64)((UINT32)sched_ticks() - g_key_t_b));
        kputs(" type=");
        kputs_hex(msg.hdr.type);
        kputs("\n");
      }
    }
    if (NWM_DIAG && g_diag_left != 0u && msg.hdr.sender == g_diag_pid &&
        g_diag_reqs < 80u) {
      g_diag_reqs++;
      kputs("[NWM] req t=");
      kputs_hex(msg.hdr.type);
      kputs("\n");
    }
    handle_request(&msg);
    n++;
  }
}

/* A window whose process is gone must not linger. Only the ring-3 case
 * needs this; the shell (pid 0) is always there. */
static void sweep_owners(void) {
  UINT32 i;

  if ((sched_ticks() - g_liveness_tick) < 40u) {
    return;
  }
  g_liveness_tick = (UINT32)sched_ticks();

  /* Health line every ~10 s, the same cadence the scheduler uses for its
   * own counters: requests served, events delivered, events dropped
   * because a client's inbox was full. */
  if (g_next_stats == 0u) {
    g_next_stats = (UINT32)sched_ticks() + 1000u;
  } else if ((UINT32)sched_ticks() >= g_next_stats) {
    g_next_stats = (UINT32)sched_ticks() + 1000u;
    kputs("[NWM] stats req=");
    kputs_hex(g_requests);
    kputs(" ev=");
    kputs_hex(g_events);
    kputs(" drop=");
    kputs_hex(g_dropped);
    /* Delivery path: keys sent straight through / parked / flushed out of the
     * backlog, frames committed / refused as empty, and paint passes. */
    kputs(" ks=");
    kputs_hex(g_key_sent);
    kputs(" kp=");
    kputs_hex(g_key_parked);
    kputs(" kf=");
    kputs_hex(g_key_flushed);
    /* Clicks and notches: parked because the queue was full / replayed from the
     * backlog, plus what the backlog had to throw away (mfo = ring full,
     * mst = window gone or aged). A non-zero mst with a stuck button is the
     * signature of a click that could not be given back. */
    kputs(" mp=");
    kputs_hex(g_mouse_parked);
    kputs(" mf=");
    kputs_hex(g_mouse_flushed);
    kputs(" mfo=");
    kputs_hex(g_mb_overflow);
    kputs(" mst=");
    kputs_hex(g_mb_stale);
    /* Focus/resize/close: parked because the queue was full / replayed out of
     * the backlog, plus what the ring had to throw away (cbo = no free slot,
     * cbst = owner gone or the entry aged out). A non-zero cbst next to a
     * client that never exited is the signature of a close nobody heard. */
    kputs(" cb=");
    kputs_hex(g_st_parked);
    kputs(" cf=");
    kputs_hex(g_st_flushed);
    kputs(" cbo=");
    kputs_hex(g_st_overflow);
    kputs(" cbst=");
    kputs_hex(g_st_gone);
    kputs(" fr=");
    kputs_hex(g_frames);
    kputs(" fx=");
    kputs_hex(g_frames_dropped);
    kputs(" pt=");
    kputs_hex(g_paints);
    /* Keystroke ladder: completed presses, worst A->B, B->C and C->D in
     * ticks, and presses whose client never came back for the key. */
    kputs(" kt=");
    kputs_hex(g_kt_n);
    kputs(" kb=");
    kputs_hex(g_kt_d1);
    kputs(" kc=");
    kputs_hex(g_kt_d2);
    kputs(" kd=");
    kputs_hex(g_kt_d3);
    kputs(" kl=");
    kputs_hex(g_kt_lost);
    /* Invalidates ignored because they came from a window other than the one
     * holding the pending key. A large kx next to a large kc used to mean
     * the reported latency was that other window's periodic repaint. */
    kputs(" kx=");
    kputs_hex(g_kt_skip);
    /* Presses whose client came back within one scheduler slice. The worst
     * case alone cannot tell "every key takes a second" from "one key hit a
     * full-window repaint", and that is the difference between a slow client
     * and a slow wake. */
    kputs(" kq=");
    kputs_hex(g_kt_fast);
    /* Worst READY-to-running delay in the last window, from the scheduler.
     * Zero or one means every wake was dispatched on the next switch; a
     * large number next to a large kc means the client was never slow, it
     * was never scheduled. */
    kputs(" wl=");
    kputs_hex(sched_wake_latency_take());
    kputs("\n");
  }

  for (i = 0; i < NWM_MAX_WINDOWS; i++) {
    nwm_window_t *w = &g_wins[i];

    if (!w->used || w->owner == NWM_PID_SHELL) {
      continue;
    }
    if (sched_find_pid(w->owner) == 0) {
      kputs("[NWM] owner gone, closing win=");
      kputs_hex(w->id);
      kputs("\n");
      if (g_focus == (int)i) {
        /* Same hand-over as req_destroy: a client that died while it had the
         * keyboard must not leave the desktop holding it. */
        focus_set(focus_heir((int)i));
      }
      z_take_out((int)i);
      damage_frame(w->rect);
      memset(w, 0, sizeof(*w));
    }
  }
}

/* Accent and wallpaper live in the design-token layer now: both modes keep
 * their own wallpapers, and the accent override picks a readable caption
 * from its luminance. The settings panel is still the only caller. */
UINT32 nwm_accent_get(void) { return nd_theme_accent(); }

void nwm_accent_set(UINT32 rgb) {
  if (ng_ctx_get() == 0) {
    return;
  }
  nd_theme_set_accent(rgb);
  ng_theme_apply();
}

UINT32 nwm_wallpaper_get(void) { return nd_theme_wallpaper(); }

void nwm_wallpaper_set(UINT32 idx) {
  if (ng_ctx_get() == 0) {
    return;
  }
  /* Decode the new photo first: the shell rebuild triggered by the theme
   * version bump below then paints it in the same tick. */
  nd_wallpaper_set(idx);
  nd_theme_set_wallpaper(idx);
  ng_theme_apply();
}

/* Mode changes come from two places (the settings panel and the shell's
 * quick settings). Both end here so the widget theme and the shell scene
 * change in the same tick. */
void nwm_theme_set_mode(UINT32 mode) {
  nd_theme_mode_t m = (mode == ND_THEME_DARK) ? ND_THEME_DARK
                     : (mode == ND_THEME_LIGHT) ? ND_THEME_LIGHT
                                                : ND_THEME_AUTO;

  nd_theme_set_mode(m);
  ng_theme_apply();
  /* The shell rebuilds on its next idle pass (theme version changed).
   * Rebuilding from inside a widget callback would free the widget that
   * is still unwinding its own press. */
}

UINT32 nwm_theme_mode(void) { return (UINT32)nd_theme_mode(); }

UINT32 nwm_window_count(void) {
  UINT32 i;
  UINT32 n = 0;

  for (i = 0; i < NWM_MAX_WINDOWS; i++) {
    if (g_wins[i].used) {
      n++;
    }
  }
  return n;
}

/* Shutdown is asked for from inside an event dispatch - a widget's action
 * runs while the shell is halfway through laying out and compositing a
 * frame - and the compositor itself runs on the timer interrupt. So the
 * request only sets a flag here; nwm_tick() plays one animation frame per
 * tick and asks the platform to power off when the screen is black. */

/* The shutdown state machine lives with the rest of the shutdown code
 * below; the tick needs its entry points. */
static void shutdown_begin(void);
static void shutdown_advance(void);
static int  g_sh_req;
static UINT32 g_sh_phase;
static UINT32 g_sh_power_hold;
#define NWM_SH_PHASE_POWER 5u
/* The timer tick is 10 ms (kernel/sched.c), so one frame per tick is a
 * 10 ms frame budget - inside the 16 ms limit - while each nwm_tick() still
 * does exactly one bounded paint. The old 2-tick hold made every frame
 * 30 ms and turned the fade into a hard cut.
 *
 * The final black frame is different: it is already composited when the
 * phase becomes POWER, but S5 must not tear it down during scanout. Hold
 * the screen for two full ticks (~20 ms, one 60 Hz refresh) before writing
 * the sleep register. */
#define NWM_SH_POWER_HOLD_TICKS 2u

/* Ask for one whole-screen compose on the next tick. Used after any other
 * writer has put pixels on the glass: the boot report page paints directly
 * into the frame buffer for its 45 s hold, and the desktop that starts
 * afterwards must not inherit "the areas I never damaged still show the old
 * page" (this laptop photographed exactly that: window chrome and title band
 * painted, client areas left as something the WM never composed). */
void nwm_repaint_all(void) {
  g_repaint_all = 1u;
}

/* The desktop loop runs at the frame rate; USB housekeeping (hot-plug scan,
 * hub children, boot log retry) runs once a second instead. */
#define NWM_HOUSEKEEPING_EVERY 60u
static UINT32 g_housekeeping_ticks;

void nwm_tick(void) {
  nd_event_t ev;

  if (!g_ready) {
    return;
  }
  /* A whole-screen repaint was asked for (see nwm_repaint_all): the glass is
   * believed to hold something that is not ours - a boot page, a text
   * console, another framebuffer writer - so every pixel has to be composed
   * again instead of the usual damage rectangles. */
  if (g_repaint_all != 0u) {
    nd_surface_t *s = screen();

    g_repaint_all = 0u;
    if (s != 0 && s->px != 0) {
      damage(nd_rect(0, 0, s->w, s->h));
      kputs("[NWM] full repaint requested by an outside writer\n");
    }
  }
  /* Service input before any shutdown branch: the tick is the only place
   * that drains the PS/2 controller and polls USB/I2C. Returning early here
   * used to leave both pointers frozen while the veil kept animating. */
  nd_input_poll();
  /* Start the keystroke ladder at the decoder's own tick stamp. A key that
   * arrives while an earlier stage is still pending does not restart it: the
   * point is to follow one keystroke all the way to the glass. A stage that
   * never advances is counted as lost and dropped, so one dead request cannot
   * pin the counters for the rest of the session. */
  if (g_kt_stage == 0u) {
    UINT32 kt = nd_input_key_tick();

    if (kt != g_kt_a) {
      g_kt_a = kt;
      g_kt_stage = 1u;
    }
  } else if ((g_kt_stage == 1u && ((UINT32)sched_ticks() - g_kt_a) > 400u) ||
             (g_kt_stage >= 2u && ((UINT32)sched_ticks() - g_kt_b) > 400u)) {
    /* Stage 1 needs the same deadline: a key the client's queue refused and
     * the backlog has not drained is parked, and without a timeout the
     * ladder sits in stage 1 for the rest of the session, so no later
     * keystroke is ever measured again. */
    g_kt_lost++;
    g_kt_stage = 0u;
  }
  /* Slow USB work - hot-plug, hub children, the boot log retry - belongs to
   * the desktop loop, not the input tick: a port that has just appeared can
   * cost tens of milliseconds to enumerate, and the pointer's movement is
   * committed after usb_hid_poll() returns. Once a second is enough for a
   * device the user has just plugged in. */
  if (++g_housekeeping_ticks >= NWM_HOUSEKEEPING_EVERY) {
    g_housekeeping_ticks = 0u;
    usb_housekeeping();
  }
  if (g_sh_req || g_sh_phase != 0u) {
    nd_event_t drop;

    while (nd_input_pop(&drop) != 0) {
      /* The shutdown veil owns the screen; discard rather than let the
       * queue fill while the user waits for power-off. */
    }
    if (g_sh_req) {
      g_sh_req = 0;
      shutdown_begin();
      return;
    }
    if (g_sh_phase == NWM_SH_PHASE_POWER) {
      /* Nothing may repaint over the last veil frame. Give it a full display
       * interval before S5 instead of killing the panel mid-scanout. */
      if (g_sh_power_hold != 0u) {
        g_sh_power_hold--;
        return;
      }
      g_sh_phase = 0;
      /* The veil is on the glass, but a write cache still has to be flushed
       * and that needs a task context. Arm the deferred path; S5 follows from
       * the next syscall (or the tick's watchdog if no task shows up). */
      power_off_deferred();
      return;
    }
    shutdown_advance();
    if (g_sh_phase == NWM_SH_PHASE_POWER) {
      g_sh_power_hold = NWM_SH_POWER_HOLD_TICKS - 1u;
    }
    return;
  }
  while (nd_input_pop(&ev) != 0) {
    route(&ev);
  }
  /* The shell's search box may have closed with the window it borrowed the
   * keyboard from still open: hand it back here, once per tick, instead of
   * waiting for the user to click that window again. A sheet keeps the
   * keyboard to itself, and so does a field the shell still owns. */
  if (g_focus < 0 && g_focus_stash >= 0 && modal_index() < 0 &&
      !nd_demo_wants_keys()) {
    nwm_shell_release();
  }
  {
    /* The live pointer state, once a second at 60 Hz. A frozen pointer or a
     * button that never lifts is invisible in the picture - the arrow is just
     * somewhere it should not be - so the tick publishes the numbers a bug
     * report needs: position, mask, controller bytes, ring occupancy, pops. */
    static UINT32 trace_seq;

    trace_seq++;
    if ((trace_seq % 60u) == 0u) {
      nd_input_trace();
    }
  }
  pump();
  /* A client that was mid-repaint when its keystrokes arrived has had a whole
   * tick to drain by now, so the parked ones can go. Clicks and notches parked
   * for the same reason are replayed in the same pass. */
  nwm_key_backlog_flush();
  nwm_mouse_backlog_flush();
  /* Focus/resize/close are states, not samples: one refused by a full queue is
   * replayed here, before the owner sweep can retire the client it was meant
   * for. A close that never lands leaves the client running forever. */
  nwm_state_backlog_flush();
  sweep_owners();
  /* Advance any open animation one frame and repaint just that window. */
  {
    UINT32 i;

    for (i = 0; i < NWM_MAX_WINDOWS; i++) {
      nwm_window_t *w = &g_wins[i];

      if (w->used == 0u || w->reveal == 0u) {
        continue;
      }
      w->reveal--;
      damage(w->rect);
    }
  }
  /* Advance the keyboard feedback pulse one frame, repainting the title band
   * it tints until it fades out. */
  if (g_diag_left != 0u) {
    g_diag_left--;
  }
  if (g_key_flash != 0u) {
    g_key_flash--;
    if (g_key_flash_win >= 0 && g_wins[g_key_flash_win].used) {
      nwm_window_t *w = &g_wins[g_key_flash_win];

      damage(nd_rect(w->rect.x, w->rect.y, w->rect.w, NWM_TITLE_H));
    }
  }
  /* The shell owns the taskbar clock; the WM owns the tick. */
  nd_demo_idle();

  if (nd_demo_take_damage_region(&g_damage)) {
    /* the shell appended its own rectangles to the frame's list */
  }
  /* The pointer is save-under in the HAL: a move puts back the pixels it
   * covered and paints the arrow itself, so it adds no scene damage and a
   * fast diagonal move cannot drag its whole path into the frame. */
  if (!nd_damage_empty(&g_damage)) {
    nd_surface_t *s = screen();

    if (s != 0) {
      nd_rect_t scr = nd_rect(0, 0, s->w, s->h);
      UINT32    i;
      UINT32    k = 0u;

      for (i = 0u; i < g_damage.n; i++) {
        nd_rect_t r = nd_rect_intersect(g_damage.r[i], scr);

        if (!nd_rect_empty(r)) {
          g_damage.r[k] = r;
          k++;
        }
      }
      g_damage.n = k;
    }
    if (!nd_damage_empty(&g_damage)) {
      /* The pointer sampled positions this frame that no window damage
       * covers; fold them into the same present instead of letting the
       * compositor open a second one. */
      nd_rect_t cur;
      if (nd_cursor_take_damage(&cur) && g_damage.n < ND_DAMAGE_MAX) {
        g_damage.r[g_damage.n] = cur;
        g_damage.n++;
      }
      paint_region(&g_damage);
      g_paints++;
      if (g_kt_stage == 3u) {
        UINT32 kt_now = (UINT32)sched_ticks();
        UINT32 kt_d;

        kt_d = g_kt_b - g_kt_a;
        if (kt_d > g_kt_d1) {
          g_kt_d1 = kt_d;
        }
        kt_d = g_kt_c - g_kt_b;
        if (g_diag_kt < 20u) {
          g_diag_kt++;
          kputs("[NWK] C dt=");
          kputs_hex(kt_d);
          kputs("\n");
        }
        if (kt_d <= 8u) {
          g_kt_fast++;
        }
        if (kt_d > g_kt_d2) {
          g_kt_d2 = kt_d;
        }
        kt_d = kt_now - g_kt_c;
        if (kt_d > g_kt_d3) {
          g_kt_d3 = kt_d;
        }
        g_kt_n++;
        g_kt_stage = 0u;
      }
      if (diag_wants(&g_diag_paint, 6u)) {
        nd_rect_t b = nd_damage_bounds(&g_damage);

        kputs("[NWM] paint n=");
        kputs_hex(g_damage.n);
        kputs(" ");
        kputs_hex((UINT64)(UINT32)b.w);
        kputs("x");
        kputs_hex((UINT64)(UINT32)b.h);
        kputs("\n");
      }
    } else {
      nd_rect_t cur;
      if (nd_cursor_take_damage(&cur)) {
        nd_damage_t only;
        only.n = 1u;
        only.r[0] = cur;
        paint_region(&only);
      }
    }
    nd_damage_reset(&g_damage);
  }
}

/* ---- shutdown --------------------------------------------------------- */

/* One finished frame of the shutdown, with `veil` black on top of it. The
 * compositor proper presents as part of paint(); this variant needs the
 * veil between the scene and the present, which is why it composes here
 * rather than reusing paint(). */
static void compose_shutdown_frame(UINT8 veil) {
  nd_surface_t *dst = target();
  nd_rect_t     clip;
  UINT32        i;

  if (dst == 0 || dst->px == 0) {
    return;
  }
  clip = nd_rect(0, 0, dst->w, dst->h);
  nd_demo_paint(clip);
  nd_surface_set_clip(dst, clip);
  for (i = 0; i < g_zcount; i++) {
    paint_window(&g_wins[g_z[i]], clip);
  }
  ng_render_overlay(clip);
  if (veil != 0u) {
    nd_blend_rect(dst, clip, ND_RGB(0, 0, 0), veil);
  }
  nd_surface_reset_clip(dst);
  nd_present(clip);
}

/* Ease-out cubic on a 0..1000 scale, the curve windows open and close on. */
static UINT32 shutdown_ease(UINT32 p) {
  UINT32 q = 1000u - p;

  return 1000u - (q * q * q) / 1000000u;
}

/* The shutdown the user sees, before the platform is asked for S5:
 *
 *   1. every window fades to black and shrinks towards its own centre at
 *      the same time, so all open programs close together rather than in
 *      some arbitrary order;
 *   2. they are removed as a group, in one frame;
 *   3. the dock drops out of the bottom of the screen;
 *   4. the wallpaper - and with it the desktop icons - fades to black;
 *   5. the screen is left black.
 *
 * power_off() then writes the S5 sleep type and the machine really turns
 * off.
 *
 * This runs on the tick, one frame at a time, instead of as a blocking
 * sequence: the compositor lives in the timer interrupt (sched.c calls
 * nwm_tick() from it), so sleeping between frames - let alone
 * blocking on a disk - would wedge the machine inside an interrupt
 * handler. The stage machine below keeps every frame a single bounded
 * paint, and the last stage asks the platform to power off. */
#define NWM_SH_PHASE_FADE    1u
#define NWM_SH_PHASE_CLEAR   2u
#define NWM_SH_PHASE_DOCK    3u
#define NWM_SH_PHASE_VEIL    4u

static UINT32    g_sh_step;
static INT32     g_sh_span;
static nd_rect_t g_sh_start[NWM_MAX_WINDOWS];

/* Ask for the shutdown from a widget action. The animation itself is played
 * by nwm_tick(), one frame per tick, because the action runs inside the
 * shell's own event dispatch and the compositor owns the timer interrupt. */
void nwm_request_shutdown(void) { g_sh_req = 1; }

int nwm_shutdown_active(void) { return (g_sh_phase != 0u) ? 1 : 0; }

/* Snapshot the windows and close the shell's menus: the first frame of the
 * animation is the desktop as the user left it. */
static void shutdown_begin(void) {
  UINT32 i;

  g_sh_phase = NWM_SH_PHASE_FADE;
  g_sh_step = 0;
  g_sh_span = nd_dock_span();
  for (i = 0; i < NWM_MAX_WINDOWS; i++) {
    g_sh_start[i] = g_wins[i].rect;
  }
  nd_shell_close_overlays();
  kputs("[NWM] shutdown: fade out ");
  kputs_hex(g_zcount);
  kputs(" windows\n");
}

/* Apply the alpha/rect state of the fade for `p` (0..1000). */
static void shutdown_fade_apply(UINT32 p) {
  UINT32 i;

  for (i = 0; i < NWM_MAX_WINDOWS; i++) {
    nwm_window_t *w = &g_wins[i];
    INT32         cw, ch, nw, nh;

    if (w->used == 0u) {
      continue;
    }
    cw = g_sh_start[i].x + g_sh_start[i].w / 2;
    ch = g_sh_start[i].y + g_sh_start[i].h / 2;
    nw = g_sh_start[i].w -
         (INT32)(((UINT64)g_sh_start[i].w * 380u * p) / 1000000u);
    nh = g_sh_start[i].h -
         (INT32)(((UINT64)g_sh_start[i].h * 380u * p) / 1000000u);
    if (nw < 24) {
      nw = 24;
    }
    if (nh < 16) {
      nh = 16;
    }
    w->rect = nd_rect(cw - nw / 2, ch - nh / 2, nw, nh);
    w->alpha = (UINT8)(255u - ((255u * p) / 1000u));
    w->reveal = 0;
  }
}

/* One animation step. Each call composes exactly one frame and returns. */
static void shutdown_advance(void) {
  UINT32 step = g_sh_step;
  UINT32 p;

  switch (g_sh_phase) {
  case NWM_SH_PHASE_FADE:
    /* 0..10: the group collapses inwards and darkens. */
    p = shutdown_ease((step * 1000u) / 10u);
    shutdown_fade_apply(p);
    compose_shutdown_frame(0u);
    if (step >= 10u) {
      g_sh_phase = NWM_SH_PHASE_CLEAR;
      g_sh_step = 0;
    } else {
      g_sh_step++;
    }
    break;
  case NWM_SH_PHASE_CLEAR: {
    UINT32 i;

    for (i = 0; i < NWM_MAX_WINDOWS; i++) {
      g_wins[i].used = 0;
    }
    g_zcount = 0;
    g_mru_count = 0;
    g_focus = -1;
    g_focus_stash = -1;
    g_drag = -1;
    g_drag_max = -1;
    g_rsz = -1;
    g_capture = -1;
    compose_shutdown_frame(0u);
    g_sh_phase = NWM_SH_PHASE_DOCK;
    g_sh_step = 0;
    kputs("[NWM] shutdown: programs closed\n");
    break;
  }
  case NWM_SH_PHASE_DOCK:
    /* 0..8: the dock accelerates out of the bottom edge. */
    p = shutdown_ease((step * 1000u) / 8u);
    nd_dock_shift((INT32)(((UINT64)g_sh_span * p) / 1000u));
    compose_shutdown_frame(0u);
    if (step >= 8u) {
      nd_dock_shift(g_sh_span);
      g_sh_phase = NWM_SH_PHASE_VEIL;
      g_sh_step = 0;
      kputs("[NWM] shutdown: dock out\n");
    } else {
      g_sh_step++;
    }
    break;
  case NWM_SH_PHASE_VEIL:
    /* 0..12: the wallpaper and the desktop fade to black. */
    compose_shutdown_frame((UINT8)((255u * step) / 12u));
    if (step >= 12u) {
      g_sh_phase = NWM_SH_PHASE_POWER;
      kputs("[NWM] shutdown: screen black, powering off\n");
    } else {
      g_sh_step++;
    }
    break;
  default:
    break;
  }
}

/* ---- boot ------------------------------------------------------------- */

void nwm_init(void) {
  memset(g_wins, 0, sizeof(g_wins));
  memset(g_z, 0, sizeof(g_z));
  g_zcount = 0;
  memset(g_mru, 0, sizeof(g_mru));
  g_mru_count = 0;
  g_next_id = 1;
  g_focus = -1;
  g_focus_stash = -1;
  g_drag = -1;
  g_drag_max = -1;
  g_rsz = -1;
  g_capture = -1;
  nd_damage_reset(&g_damage);
  g_requests = 0;
  g_events = 0;
  g_dropped = 0;
  g_key_sent = 0;
  g_key_parked = 0;
  g_key_flushed = 0;
  g_mouse_parked = 0;
  g_mouse_flushed = 0;
  memset(g_st, 0, sizeof(g_st));
  g_st_parked = 0;
  g_st_flushed = 0;
  g_st_overflow = 0;
  g_st_gone = 0;
  g_kt_stage = 0;
  g_kt_win = 0;
  g_kt_skip = 0;
  g_key_t_first = 1u;
  g_frames = 0;
  g_frames_dropped = 0;
  g_paints = 0;
  g_diag_frame = 0;
  g_diag_paint = 0;
  g_diag_key = 0;
  g_diag_kt = 0;
  g_liveness_tick = 0;
  g_key_flash = 0;
  g_key_flash_win = -1;
  g_key_flash_key = 0;

  if (ipc_port_create(NWM_PORT_NAME, NWM_PID_SHELL, 0, &g_port) != IPC_OK) {
    kputs("[NWM] ERROR: no IPC port for the window manager\n");
    return;
  }

  /* The compositor buffer belongs to NovusDisplay (nd_init), so the shell
   * and the WM share one; nothing to allocate here. Point the widget
   * library at it and repaint everything once, because the scene it holds
   * was built before the WM existed. */
  {
    nd_surface_t *scr = target();

    if (scr != 0 && scr->px != 0) {
      ng_ctx_t *ctx = ng_ctx_get();

      if (ctx != 0) {
        ctx->surf = scr;
      }
      nd_damage_reset(&g_damage);
      damage(nd_rect(0, 0, scr->w, scr->h));
    }
    kputs(nd_canvas_buffered() ? "[NWM] compositor: double buffered\n"
                              : "[NWM] compositor: direct to framebuffer\n");
  }

  g_ready = 1;
  kputs("[NWM] Novus-WM up: protocol ");
  kputs_hex(NWM_PROTO_VERSION);
  kputs(", port ");
  kputs_hex(g_port);
  kputs(", max ");
  kputs_hex(NWM_MAX_WINDOWS);
  kputs(" windows\n");
  (void)nwm_selftest();
}

/* ---- self test -------------------------------------------------------- */

/* Drive the real request handlers with synthetic messages, the way a
 * client would, and check the state they leave behind. Runs before ring 3
 * so a protocol bug shows up in the boot log instead of in the desktop. */
static void fake_msg(ipc_msg_t *m, UINT16 type, UINT64 sender,
                     const void *payload, UINT32 len) {
  memset(m, 0, sizeof(*m));
  m->hdr.magic = IPC_MAGIC;
  m->hdr.type = type;
  m->hdr.sender = sender;
  m->hdr.target = g_port;
  m->hdr.len = len;
  if (payload != 0 && len != 0u && len <= IPC_PAYLOAD_MAX) {
    memcpy(m->payload, payload, len);
  }
}

static int expect(int cond, const char *what) {
  if (!cond) {
    /* Unconditional, like the verdict below: a named failure is the only thing
     * that makes a red selftest actionable, and kputs would hide it. */
    klog_output("[NWM] FAIL: ");
    klog_output(what);
    klog_output("\n");
  }
  return cond;
}

static UINT32 id_of_owner(UINT64 owner) {
  UINT32 i;

  for (i = 0; i < NWM_MAX_WINDOWS; i++) {
    if (g_wins[i].used && g_wins[i].owner == owner) {
      return g_wins[i].id;
    }
  }
  return 0;
}


int nwm_selftest(void) {
  ipc_msg_t    m;
  nwm_create_t c;
  nwm_move_t   mv;
  nwm_draw_t   dr;
  nwm_effect_t ef;
  UINT32       saved_req = g_requests;
  UINT32       a, b;
  int          pass = 1;

  if (!g_ready) {
    return 0;
  }

  /* Two windows from two fake processes, overlapping on purpose. */
  memset(&c, 0, sizeof(c));
  c.x = 120;
  c.y = 120;
  c.w = 320;
  c.h = 200;
  memcpy(c.title, "selftest A", 10);
  fake_msg(&m, NWM_REQ_CREATE, 0xF001ull, &c, sizeof(c));
  handle_request(&m);
  c.x = 200;
  c.y = 160;
  memcpy(c.title, "selftest B", 10);
  fake_msg(&m, NWM_REQ_CREATE, 0xF002ull, &c, sizeof(c));
  handle_request(&m);

  a = id_of_owner(0xF001ull);
  b = id_of_owner(0xF002ull);
  pass &= expect(a != 0u && b != 0u, "create");
  pass &= expect(g_zcount == 2u, "z-order depth");
  pass &= expect(g_z[1] == (UINT8)win_index(b), "newest is on top");
  pass &= expect(hit_test(250, 200) == win_index(b), "hit test picks top");

  {
    task_t *front = sched_find_name("spin");
    task_t *back = sched_find_name("selftest");

    if (front != 0 && back != 0) {
      win_get(a)->owner = front->pid;
      win_get(b)->owner = front->pid;
      fake_msg(&m, NWM_REQ_FOCUS, front->pid, &a, 4);
      handle_request(&m);
      pass &= expect(front->foreground && front->slice == 8u, "focus boosts owner");
      front->slice = 7u;
      fake_msg(&m, NWM_REQ_FOCUS, front->pid, &b, 4);
      handle_request(&m);
      pass &= expect(front->slice == 7u, "same owner keeps remaining slice");
      win_get(b)->owner = back->pid;
      fake_msg(&m, NWM_REQ_FOCUS, front->pid, &a, 4);
      handle_request(&m);
      fake_msg(&m, NWM_REQ_FOCUS, back->pid, &b, 4);
      handle_request(&m);
      pass &= expect(!front->foreground && front->slice == 4u &&
                         back->foreground && back->slice == 8u,
                     "focus transfers weight");
      fake_msg(&m, NWM_REQ_MINIMIZE, back->pid, &b, 4);
      handle_request(&m);
      /* The keyboard must land on the window that is still on screen (a),
       * not on the desktop: minimizing the front window and then typing went
       * to nd_demo_dispatch until the window below was clicked. */
      pass &= expect(!back->foreground && back->slice == 4u &&
                         win_get(b)->state == 1u && g_focus == win_index(a),
                     "minimize hands the keyboard to the window below");
      fake_msg(&m, NWM_REQ_FOCUS, back->pid, &b, 4);
      handle_request(&m);
      pass &= expect(win_get(b)->state == 0u && back->foreground,
                     "focus restores minimized window");
      /* Same rule through the shell's title-bar menu, which goes through
       * nwm_window_command() instead of a REQ_MINIMIZE. */
      nwm_window_command(b, 1u);
      pass &= expect(win_get(b)->state == 1u && g_focus == win_index(a),
                     "menu minimize also hands the keyboard over");
      nwm_window_command(b, 0u);
      pass &= expect(win_get(b)->state == 0u && g_focus == win_index(b),
                     "menu restore takes it back");
      /* Alt+Tab: b is in front, so the switcher must bring up the window one
       * step down the stack and move the keyboard with it; Alt+Shift+Tab walks
       * the other way. A minimized window takes part too, which is the whole
       * point of a keyboard switcher on a desktop whose dock needs a mouse. */
      alt_tab(0);
      pass &= expect(g_focus == win_index(a) &&
                         g_z[g_zcount - 1u] == (UINT8)win_index(a),
                     "alt-tab returns to the window used before");
      alt_tab(1);
      pass &= expect(g_focus == win_index(b) &&
                         g_z[g_zcount - 1u] == (UINT8)win_index(b),
                     "alt-tab walks back with shift");
      nwm_window_command(a, 1u);
      pass &= expect(win_get(a)->state == 1u && g_focus == win_index(b),
                     "minimizing the back window leaves the focus alone");
      alt_tab(0);
      pass &= expect(win_get(a)->state == 0u && g_focus == win_index(a),
                     "alt-tab takes the keyboard to a minimized window");
      alt_tab(0);
      pass &= expect(g_focus == win_index(b), "alt-tab wraps past the front");
      /* Alt+F4 is the desktop's own close key. The key only reaches the WM at
       * all now that the decoder knows the function row, so the predicate is
       * pinned here: it needs F4 *and* Alt, and nothing else counts. The event
       * is volatile so gcc cannot fold the calls and delete the strings with
       * them - the first cut of this block left only two of the five behind. */
      {
        volatile nd_event_t k;
        const nd_event_t   *kp = (const nd_event_t *)&k;

        memset((void *)&k, 0, sizeof(k));
        k.type = ND_EV_KEY;
        k.key = ND_KEY_F4;
        k.mods = ND_MOD_ALT;
        pass &= expect(is_alt_f4(kp), "alt-f4 is the close shortcut");
        k.mods = 0;
        pass &= expect(!is_alt_f4(kp), "f4 without alt is not a close");
        k.key = ND_KEY_F5;
        k.mods = ND_MOD_ALT;
        pass &= expect(!is_alt_f4(kp), "alt-f5 is still the reload key");
        k.key = ND_KEY_TAB;
        pass &= expect(!is_alt_f4(kp), "alt-tab is not a close");
        k.type = ND_EV_MOUSE_DOWN;
        k.key = ND_KEY_F4;
        pass &= expect(!is_alt_f4(kp), "a mouse event is never alt-f4");
      }
      focus_set(-1);
      win_get(a)->owner = 0xF001ull;
      win_get(b)->owner = 0xF002ull;
    }
  }

  /* Move, draw, effect. */
  memset(&mv, 0, sizeof(mv));
  mv.win = b;
  mv.x = 600;
  mv.y = 400;
  fake_msg(&m, NWM_REQ_MOVE, 0xF002ull, &mv, sizeof(mv));
  handle_request(&m);
  pass &= expect(win_get(b) != 0 && win_get(b)->rect.x == 600, "move");

  memset(&dr, 0, sizeof(dr));
  dr.win = a;
  dr.count = 2;
  dr.cmd[0].op = NWM_OP_FILL;
  dr.cmd[0].w = 40;
  dr.cmd[0].h = 20;
  dr.cmd[0].color = ND_RGB(0x20, 0x80, 0xC0);
  dr.cmd[1].op = NWM_OP_FRAME;
  dr.cmd[1].w = 100;
  dr.cmd[1].h = 50;
  dr.cmd[1].h = 50;
  fake_msg(&m, NWM_REQ_DRAW, 0xF001ull, &dr, sizeof(dr));
  handle_request(&m);
  pass &= expect(win_get(a) != 0 && win_get(a)->draw_n == 2u, "draw list");

  {
    nwm_shape_t shape;
    nwm_text_t text;
    nwm_window_t *window = win_get(a);
    memset(&shape, 0, sizeof(shape));
    memset(&text, 0, sizeof(text));
    shape.win = text.win = a;
    shape.op = NWM_OP_FILL;
    shape.w = 40;
    shape.h = 20;
    text.len = 2;
    memcpy(text.text, "UI", 2);
    fake_msg(&m, NWM_REQ_CLEAR, 0xF001ull, &a, sizeof(a));
    handle_request(&m);
    fake_msg(&m, NWM_REQ_SHAPE, 0xF001ull, &shape, sizeof(shape));
    handle_request(&m);
    fake_msg(&m, NWM_REQ_TEXT, 0xF001ull, &text, sizeof(text));
    handle_request(&m);
    pass &= expect(window->frame_open && window->shape_n == 0 &&
                       window->pend_shape_n == 1 && window->pend_text_n == 1,
                   "client frame stays pending until invalidate");
    fake_msg(&m, NWM_REQ_INVALIDATE, 0xF001ull, &a, sizeof(a));
    handle_request(&m);
    pass &= expect(!window->frame_open && window->shape_n == 1 &&
                       window->text_n == 1, "client frame commits both lists");
    pass &= expect(client_rect(window).h + NWM_TITLE_H + 1 == window->rect.h,
                   "client height includes bottom border");
    window->state = 1;
    pass &= expect(nwm_activate_owner(0xF001ull) && window->state == 0 &&
                       g_focus == win_index(a) && g_z[g_zcount - 1] == win_index(a),
                   "launcher restores and focuses existing window");
  }

  /* The keyboard the shell borrowed for its search box comes back by itself.
   * nwm_shell_grab() is what the start menu does when its box is clicked, and
   * nothing used to undo it: after the card closed the window behind still
   * had g_focus == -1 and swallowed every keystroke until it was clicked. */
  {
    int ai = win_index(a);

    nwm_shell_grab();
    pass &= expect(g_focus == -1 && g_focus_stash == ai,
                   "shell's text field takes the keyboard");
    nwm_shell_release();
    pass &= expect(g_focus == ai && g_focus_stash == -1,
                   "keyboard returns to the window without a click");
  }

  memset(&ef, 0, sizeof(ef));
  ef.win = a;
  ef.alpha = 100;
  fake_msg(&m, NWM_REQ_EFFECT, 0xF001ull, &ef, sizeof(ef));
  handle_request(&m);
  pass &= expect(win_get(a) != 0 && win_get(a)->alpha == 100u, "effect");

  /* Clamping: a window cannot be smaller than the decorations allow. */
  {
    nwm_resize_t rs;

    memset(&rs, 0, sizeof(rs));
    rs.win = a;
    rs.w = 10;
    rs.h = 10;
    fake_msg(&m, NWM_REQ_RESIZE, 0xF001ull, &rs, sizeof(rs));
    handle_request(&m);
    pass &= expect(win_get(a) != 0 && win_get(a)->rect.w == NWM_MIN_W &&
                       win_get(a)->rect.h == NWM_MIN_H,
                   "minimum size");
  }

  /* Edge resize: the pressed edge follows the pointer, the opposite one stays
   * put, and the minimum size pushes the pressed edge back instead of letting
   * it cross the anchor. The grip only exists on a normal window and only on
   * the three free sides - the caption owns the top band and its buttons. */
  {
    nd_rect_t     base;
    nd_rect_t     r;
    nwm_resize_t  rs;
    nwm_window_t *w = win_get(a);

    /* Give A a normal body first: it was left at the minimum size above, and
     * the point of these cases is arithmetic on a frame that can shrink. The
     * geometry is read back from the window rather than written as constants,
     * so the compiler cannot fold the comparisons away and the assertions
     * really run. */
    memset(&rs, 0, sizeof(rs));
    rs.win = a;
    rs.w = 400;
    rs.h = 300;
    fake_msg(&m, NWM_REQ_RESIZE, 0xF001ull, &rs, sizeof(rs));
    handle_request(&m);
    base = (w != 0) ? w->rect : nd_rect(200, 200, 400, 300);

    r = resize_geometry(base, NWM_EDGE_R, 60, 0);
    pass &= expect(r.w == base.w + 60 && r.x == base.x && r.h == base.h,
                   "dragging the right edge widens the frame");
    r = resize_geometry(base, NWM_EDGE_L, 60, 0);
    pass &= expect(r.x == base.x + 60 && r.w == base.w - 60 &&
                       r.x + r.w == base.x + base.w,
                   "dragging the left edge keeps the right one still");
    r = resize_geometry(base, NWM_EDGE_L, base.w + 100, 0);
    pass &= expect(r.w == NWM_MIN_W && r.x + r.w == base.x + base.w,
                   "the left edge stops at the minimum width");
    r = resize_geometry(base, (UINT8)(NWM_EDGE_L | NWM_EDGE_B), 40, 50);
    pass &= expect(r.x == base.x + 40 && r.w == base.w - 40 &&
                       r.h == base.h + 50,
                   "a corner drag moves both edges it grabbed");
    r = resize_geometry(base, NWM_EDGE_B, 0, -(base.h + 100));
    pass &= expect(r.h == NWM_MIN_H,
                   "the bottom edge stops at the minimum height");
    if (w != 0) {
      w->state = 0u;
      pass &= expect(frame_edge(w, w->rect.x + w->rect.w - 2,
                                w->rect.y + w->rect.h - 3) ==
                         (UINT8)(NWM_EDGE_R | NWM_EDGE_B),
                     "the bottom-right corner is a resize grip");
      pass &= expect(frame_edge(w, w->rect.x + w->rect.w - 2, w->rect.y + 4) == 0u,
                     "the caption keeps its edges for the move");
      pass &= expect(frame_edge(w, w->rect.x + w->rect.w / 2,
                                w->rect.y + w->rect.h / 2) == 0u,
                     "the client area is not a grip");
      w->state = 2u;
      pass &= expect(frame_edge(w, w->rect.x + w->rect.w - 2,
                                w->rect.y + w->rect.h - 3) == 0u,
                     "a maximized frame has nothing to pull");
      w->state = 0u;
    }

    /* The outside band. Six logical pixels scale to four real ones at
     * 1024x768, so a press one pixel past the edge has to work too - that is
     * the difference between a grip a mouse can find and one it cannot. The
     * rect goes through volatile so gcc cannot fold these calls away. */
    {
      volatile nd_rect_t vr;
      nd_rect_t          rr;
      INT32              s = ng_ui_px(NWM_GRIP_OUT_PX);
      INT32              midy;

      if (s < 1) {
        s = 1;
      }
      vr.x = 100;
      vr.y = 100;
      vr.w = 300;
      vr.h = 200;
      rr = *(const nd_rect_t *)&vr;
      midy = rr.y + rr.h / 2;
      pass &= expect(edge_band_outside(&rr, s, rr.x + rr.w + 1, midy) == NWM_EDGE_R,
                     "a pixel right of the frame is a right-edge grab");
      pass &= expect(edge_band_outside(&rr, s, rr.x - 1, midy) == NWM_EDGE_L,
                     "a pixel left of the frame is a left-edge grab");
      pass &= expect(edge_band_outside(&rr, s, rr.x + rr.w / 2,
                                       rr.y + rr.h + 1) == NWM_EDGE_B,
                     "a pixel below the frame is a bottom-edge grab");
      pass &= expect(edge_band_outside(&rr, s, rr.x + rr.w + s + 1, midy) == 0u,
                     "past the slack it is desktop, not a grab");
      pass &= expect(edge_band_outside(&rr, s, rr.x + rr.w + 1, rr.y + 4) == 0u,
                     "the caption band stays a caption outside the frame too");
      pass &= expect(edge_band_outside(&rr, s, rr.x + rr.w - 20, midy) == 0u,
                     "a point inside the frame is not the outside band");
    }

    /* Maximize a window that is minimized *from* a maximized state: the
     * restore rectangle is still the pre-maximize geometry and must survive,
     * or the window is stuck at full size for the rest of the session. */
    if (w != 0) {
      nd_rect_t orig = w->rect;

      w->state = 0u;
      w->was_max = 0u;
      win_maximize(w);
      win_minimize(w);
      win_maximize(w);
      win_unmaximize(w);
      pass &= expect(w->state == 0u && w->rect.x == orig.x && w->rect.y == orig.y &&
                         w->rect.w == orig.w && w->rect.h == orig.h,
                     "maximizing a minimized-maximized window keeps its old size");

      /* Dragging a maximized caption puts the frame back where it was before
       * it was maximized, and only once the pointer actually travelled: a
       * click and the two halves of a double click must leave it maximized. */
      {
        nd_rect_t want = w->rect;

        win_maximize(w);
        pass &= expect(drag_restore_maximized(w, 2, 1) == 0u && w->state == 2u,
                       "a click on a maximized caption does not restore it");
        pass &= expect(drag_restore_maximized(w, 40, 0) == 1u && w->state == 0u &&
                           w->rect.x == want.x && w->rect.y == want.y &&
                           w->rect.w == want.w && w->rect.h == want.h,
                       "dragging a maximized caption restores its old size");
        pass &= expect(drag_restore_maximized(w, 40, 0) == 0u,
                       "the second sample of a restored drag is just a move");
        pass &= expect(drag_offset_in(w, 4096) ==
                           ((want.w - NWM_TITLE_H > 1) ? want.w - NWM_TITLE_H : 1) &&
                           drag_offset_in(w, -5) == 1,
                       "the grab point stays on the restored caption");
      }
    }
  }

  /* Ownership: a third process may not steer A. */
  {
    INT32 before = (win_get(a) != 0) ? win_get(a)->rect.x : -1;

    memset(&mv, 0, sizeof(mv));
    mv.win = a;
    mv.x = 700;
    mv.y = 700;
    fake_msg(&m, NWM_REQ_MOVE, 0xF003ull, &mv, sizeof(mv));
    handle_request(&m);
    pass &= expect(win_get(a) != 0 && win_get(a)->rect.x == before, "denied");
  }

  /* Keyboard backlog: an entry that can never be delivered again must not hold
   * the ring. Two are parked for windows that no longer exist; the first one has
   * to be dropped and the second one still has to be looked at, because a flush
   * that stopped at the first bad entry is how the ring filled up and every
   * later keystroke ended up on the floor. */
  {
    nwm_ev_key_t k;
    UINT32       dropped_before = g_key_gone + g_key_stale;

    memset(&k, 0, sizeof(k));
    k.key = 'w';
    k.win = 0x7FFFu;
    pass &= expect(key_park(0xF001ull, &k) == 1u, "park for a closed window");
    k.win = 0x7FFEu;
    pass &= expect(key_park(0xF002ull, &k) == 1u, "park behind it");
    nwm_key_backlog_flush();
    pass &= expect(g_key_count == 0u, "a dead window does not wedge the ring");
    pass &= expect(g_key_gone + g_key_stale - dropped_before == 2u,
                   "both entries accounted for");
  }
  /* Every stale reason on its own: aged out, window closed, window id reused
   * by another owner, process gone. */
  {
    nwm_ev_key_t k;
    UINT32       stale_before = g_key_stale;

    memset(&k, 0, sizeof(k));
    k.key = 'y';
    k.win = a;
    pass &= expect(key_park(0xF001ull, &k) == 1u, "park an aged key");
    g_key_tick[(g_key_head + g_key_count - 1u) % NWM_KEY_BACKLOG] =
        (UINT32)sched_ticks() - NWM_KEY_PARK_TICKS;
    k.win = 0x7FFFu;
    pass &= expect(key_park(0xF001ull, &k) == 1u, "park for a closed window");
    k.win = b;
    pass &= expect(key_park(0xF009ull, &k) == 1u, "park across a reused id");
    k.win = a;
    pass &= expect(key_park(0xF008ull, &k) == 1u, "park for a dead process");
    nwm_key_backlog_flush();
    pass &= expect(g_key_count == 0u, "stale keys are dropped, not retried");
    pass &= expect(g_key_stale - stale_before == 4u, "four stale reasons");
  }

  /* Mouse backlog: a press, a release or a notch refused by a full queue has to
   * be replayed, because the client acts on each one exactly once. A release
   * that never arrives leaves the button latched down, so every later motion is
   * a drag - the shape of "the window stopped reacting" after a busy client. */
  {
    nd_event_t e;
    UINT32     stale_before = g_mb_stale;

    memset(&e, 0, sizeof(e));
    e.type = ND_EV_MOUSE_DOWN;
    e.button = ND_BUTTON_LEFT;
    /* The parked entry has to survive a flush that looks at it while the
     * window is still there: nothing else in the selftest owns a real client
     * inbox, so the only honest assertions are the drop reasons. */
    e.x = 100;
    e.y = 100;
    pass &= expect(mouse_park(0xF001ull, 0x7FFFu, &e) == 1u,
                   "park a click on a closed window");
    e.type = ND_EV_MOUSE_UP;
    pass &= expect(mouse_park(0xF002ull, 0x7FFEu, &e) == 1u,
                   "park the release behind it");
    nwm_mouse_backlog_flush();
    pass &= expect(g_mb_count == 0u, "a dead window does not wedge the ring");
    pass &= expect(g_mb_stale - stale_before == 2u,
                   "both dead-window clicks accounted for");

    /* One stale reason per flush, so a flush that stopped at the first bad
     * entry would leave a non-zero depth here. */
    stale_before = g_mb_stale;
    e.type = ND_EV_WHEEL;
    e.dy = 1;
    pass &= expect(mouse_park(0xF001ull, a, &e) == 1u, "park an aged notch");
    g_mb_tick[(g_mb_head + g_mb_count - 1u) % NWM_MOUSE_BACKLOG] =
        (UINT32)sched_ticks() - NWM_MOUSE_PARK_TICKS;
    pass &= expect(mouse_park(0xF009ull, b, &e) == 1u,
                   "park across a reused id");
    pass &= expect(mouse_park(0xF008ull, a, &e) == 1u,
                   "park for a dead process");
    nwm_mouse_backlog_flush();
    pass &= expect(g_mb_count == 0u, "stale clicks are dropped, not retried");
    pass &= expect(g_mb_stale - stale_before == 3u, "three stale reasons");

    /* Head advance: the first entry can never be delivered (its pid is gone),
     * and the entry queued behind it is stale for a different reason. One flush
     * has to walk past both. If it stopped at the first failure, the ring would
     * fill up here and every later click would be dropped at the door - the
     * keyboard bug in its mouse form. */
    {
      UINT32 stale2 = g_mb_stale;

      e.type = ND_EV_MOUSE_DOWN;
      pass &= expect(mouse_park(0xF008ull, a, &e) == 1u,
                     "park for a process that is gone");
      e.type = ND_EV_MOUSE_UP;
      pass &= expect(mouse_park(0xF009ull, b, &e) == 1u,
                     "park for a window another owner took over");
      nwm_mouse_backlog_flush();
      pass &= expect(g_mb_count == 0u && g_mb_stale - stale2 == 2u,
                     "one flush walks past both dead entries");
    }

    /* Ring pressure must be counted, not silent: fill it and see the extra
     * park refused with the overflow counter moving. */
    {
      UINT32 ovf_before = g_mb_overflow;
      UINT32 i;

      for (i = 0; i < NWM_MOUSE_BACKLOG; i++) {
        e.type = ND_EV_MOUSE_DOWN;
        e.x = (INT16)(10 + i);
        (void)mouse_park(0xF001ull, a, &e);
      }
      pass &= expect(mouse_park(0xF001ull, a, &e) == 0u &&
                         g_mb_overflow - ovf_before == 1u,
                     "a full click ring drops loudly");
      /* Drain it: the owner has no inbox, so every entry is accounted for in
       * one pass instead of the ring staying full for the rest of the session. */
      nwm_mouse_backlog_flush();
      pass &= expect(g_mb_count == 0u, "a full ring drains to empty");
    }
  }

  /* State backlog: focus, resize and close are not samples, they are states.
   * A close the client never receives leaves its process running against a
   * window that no longer exists, and a lost focus leaves the caret drawn in
   * the wrong window - neither is repaired by the next event, unlike pointer
   * motion. The ring is checked here for the three things that decide whether
   * it can help: it coalesces repeated states for the same window, it refuses
   * loudly when full, and one flush drains it even though none of these fake
   * owners has an inbox. */
  {
    nwm_ev_focus_t f;
    nwm_ev_resize_t rs;
    UINT32         parked_before = g_st_parked;
    UINT32         gone_before = g_st_gone;
    UINT32         i;

    memset(&f, 0, sizeof(f));
    f.win = a;
    f.focused = 1;
    pass &= expect(nwm_state_backlog_depth() == 0u, "state ring starts empty");
    pass &= expect(state_park(0xF001ull, a, NWM_EV_FOCUS, &f, sizeof(f)) == 1u,
                   "park a focus");
    f.focused = 0;
    pass &= expect(state_park(0xF001ull, a, NWM_EV_FOCUS, &f, sizeof(f)) == 1u &&
                       nwm_state_backlog_depth() == 1u,
                   "a newer focus replaces the parked one");
    pass &= expect(g_st_parked - parked_before == 2u,
                   "both focus posts are counted");
    /* The inline path must not take a slot: the shell is dispatched directly,
     * so a state addressed to it can never be stuck behind a full queue. */
    pass &= expect(state_park(0xF001ull, a, NWM_EV_CLOSE, &a, 4) == 1u &&
                       nwm_state_backlog_depth() == 2u,
                   "close gets its own slot");

    /* A resize for the same window also coalesces, and keeps the newest size
     * rather than the first one: the client has to lay out for what the
     * window is now, not what it was when the queue was busy. */
    rs.win = a;
    rs.w = 640;
    rs.h = 480;
    pass &= expect(state_park(0xF001ull, a, NWM_EV_RESIZE, &rs, sizeof(rs)) ==
                       1u,
                   "park a resize");
    rs.w = 800;
    rs.h = 600;
    pass &= expect(state_park(0xF001ull, a, NWM_EV_RESIZE, &rs, sizeof(rs)) ==
                       1u,
                   "a newer resize replaces it");
    for (i = 0; i < NWM_STATE_BACKLOG; i++) {
      if (g_st[i].used != 0u && g_st[i].type == NWM_EV_RESIZE) {
        UINT32 w = 0;
        UINT32 h = 0;

        memcpy(&w, g_st[i].payload + 4, 4);
        memcpy(&h, g_st[i].payload + 8, 4);
        pass &= expect(w == 800u && h == 600u, "the newer size survived");
      }
    }

    /* Ring pressure has to be visible, not silent. */
    {
      UINT32 j;
      UINT32 ovf_before;

      for (j = 0; j < NWM_STATE_BACKLOG; j++) {
        (void)state_park(0xF002ull, a + j, NWM_EV_CLOSE, &a, 4);
      }
      ovf_before = g_st_overflow;
      pass &= expect(nwm_state_backlog_depth() == NWM_STATE_BACKLOG,
                     "the ring fills up to its size");
      pass &= expect(state_park(0xF003ull, b, NWM_EV_CLOSE, &b, 4) == 0u &&
                         g_st_overflow - ovf_before == 1u,
                     "a full state ring refuses loudly");
    }
    /* None of these owners exists, so a single flush has to walk the whole
     * ring and account for every entry instead of leaving it full for the rest
     * of the session (that is the shape of the keyboard bug in its state
     * form). */
    nwm_state_backlog_flush();
    pass &= expect(nwm_state_backlog_depth() == 0u,
                   "one flush drains the whole state ring");
    pass &= expect(g_st_gone - gone_before == NWM_STATE_BACKLOG,
                   "every dead-owner state is accounted for");

    /* Aged entries are dropped even if the owner would still take them: a
     * focus delivered three seconds late is worse than no focus at all. */
    gone_before = g_st_gone;
    memset(&f, 0, sizeof(f));
    f.win = b;
    f.focused = 1;
    pass &= expect(state_park(0xF004ull, b, NWM_EV_FOCUS, &f, sizeof(f)) == 1u,
                   "park a focus to age out");
    for (i = 0; i < NWM_STATE_BACKLOG; i++) {
      if (g_st[i].used != 0u) {
        g_st[i].tick = (UINT32)sched_ticks() - NWM_STATE_PARK_TICKS;
      }
    }
    nwm_state_backlog_flush();
    pass &= expect(nwm_state_backlog_depth() == 0u &&
                       g_st_gone - gone_before == 1u,
                   "an aged state is dropped, not delivered late");

    /* state_post must never park for the shell: the desktop is dispatched
     * inline, so a state for it cannot be stuck behind a client's queue. */
    memset(&f, 0, sizeof(f));
    state_post(NWM_PID_SHELL, b, NWM_EV_FOCUS, &f, sizeof(f));
    pass &= expect(nwm_state_backlog_depth() == 0u,
                   "a state for the shell is never parked");
  }

  /* Tear down in the same order a client would. Closing the window that held
   * the keyboard hands it to the window underneath rather than dropping the
   * focus to the desktop, where every later keystroke went to the shell.
   *
   * The heir has to be a *live* process, which is what focus_heir() enforces
   * and what a real window always is. The fake 0xF002 pid this block used to
   * leave on b made the heir lookup skip it and fall back to the desktop, so
   * the assertion below was red on every boot and nobody knew: the verdict
   * went through kputs(), which is compiled out of a release build. */
  {
    /* The heir has to be a process focus_heir() considers alive. The shell is
     * the one owner that always is (it is the desktop), so the window that is
     * supposed to inherit the keyboard is handed to it; the fake 0xF002 pid
     * this block used to leave on b made the heir walk skip it and fall
     * straight to the desktop, so the assertion below was red on every boot
     * and nobody knew (the verdict went through kputs, compiled out of a
     * release build). */
    UINT64 b_owner = NWM_PID_SHELL;

    win_get(b)->owner = b_owner;
    fake_msg(&m, NWM_REQ_DESTROY, 0xF001ull, &a, 4);
    handle_request(&m);
    pass &= expect(g_focus == (int)win_index(b),
                   "focus moves to the window below the closed one");
    fake_msg(&m, NWM_REQ_DESTROY, b_owner, &b, 4);
    handle_request(&m);
    pass &= expect(g_focus == -1,
                   "last window closed: focus back to the desktop");
    pass &= expect(g_zcount == 0u, "destroy");
  }

  /* An unknown request must be refused, not crash and not create. */
  fake_msg(&m, 0x7FFFu, 0xF001ull, 0, 0);
  handle_request(&m);
  pass &= expect(g_zcount == 0u, "unknown request ignored");

  g_requests = saved_req; /* the boot log budget belongs to real clients */
  /* The verdict is printed unconditionally, not through kputs(): kputs is a
   * no-op unless CONFIG_NOVUS_LOG_DEBUG is 1, so in a release build every
   * assertion above was compiled out of the serial log and a WM that failed
   * its own selftest booted silently. One line on every boot is cheap, and it
   * turns the suite into something a release image is accountable for. */
  klog_output("[NWM] selftest: ");
  klog_output(pass ? "PASS" : "FAIL");
  klog_output("\n");
  return pass;
}

/* ---- kernel-callable API ---------------------------------------------- */

/* One request, driven exactly like a client's: the same handlers, the same
 * ownership rules, the same window table. The only difference is that the
 * answer comes back through g_kernel_status instead of an inbox message. */
static int nwm_kernel_request(UINT64 owner, UINT16 type, const void *payload,
                              UINT32 len, UINT32 *out_win) {
  ipc_msg_t m;

  if (!g_ready || owner == 0u) {
    return NWM_EBADWIN;
  }
  if ((len != 0u && payload == 0) || len > IPC_PAYLOAD_MAX) {
    return NWM_EBADPAY;
  }
  memset(&m, 0, sizeof(m));
  m.hdr.magic = IPC_MAGIC;
  m.hdr.type = type;
  m.hdr.sender = owner;
  m.hdr.target = g_port;
  m.hdr.len = len;
  if (len != 0u) {
    memcpy(m.payload, payload, len);
  }
  g_kernel_call = 1;
  g_kernel_status = NWM_OK;
  g_kernel_win = 0;
  handle_request(&m);
  g_kernel_call = 0;
  if (out_win != 0) {
    *out_win = g_kernel_win;
  }
  return g_kernel_status;
}

int nwm_owner_create(UINT64 owner, const char *title, INT32 x, INT32 y,
                     INT32 w, INT32 h, UINT32 *win) {
  nwm_create_t c;
  UINT32       i;

  memset(&c, 0, sizeof(c));
  c.x = x;
  c.y = y;
  c.w = w;
  c.h = h;
  if (title != 0) {
    for (i = 0; i + 1u < NWM_TITLE_MAX && title[i] != '\0'; i++) {
      c.title[i] = title[i];
    }
  }
  return nwm_kernel_request(owner, NWM_REQ_CREATE, &c, sizeof(c), win);
}

int nwm_owner_destroy(UINT64 owner, UINT32 win) {
  return nwm_kernel_request(owner, NWM_REQ_DESTROY, &win, 4u, 0);
}

int nwm_owner_clear(UINT64 owner, UINT32 win) {
  nwm_win_t r;

  r.win = win;
  return nwm_kernel_request(owner, NWM_REQ_CLEAR, &r, sizeof(r), 0);
}

int nwm_owner_shape(UINT64 owner, UINT32 win, UINT8 op, INT16 x, INT16 y,
                    INT16 w, INT16 h, UINT32 color) {
  nwm_shape_t s;

  memset(&s, 0, sizeof(s));
  s.win = win;
  s.op = op;
  s.x = x;
  s.y = y;
  s.w = w;
  s.h = h;
  s.color = color;
  return nwm_kernel_request(owner, NWM_REQ_SHAPE, &s, sizeof(s), 0);
}

int nwm_owner_text(UINT64 owner, UINT32 win, INT16 x, INT16 y, UINT8 scale,
                   const char *text, UINT32 len, UINT32 color) {
  nwm_text_t t;
  UINT32     i;

  memset(&t, 0, sizeof(t));
  t.win = win;
  t.x = x;
  t.y = y;
  t.scale = scale;
  t.color = color;
  if (text != 0) {
    if (len >= NWM_TEXT_MAX) {
      len = NWM_TEXT_MAX - 1u;
    }
    for (i = 0; i < len && text[i] != '\0'; i++) {
      t.text[i] = text[i];
    }
    t.len = (UINT8)i;
  }
  return nwm_kernel_request(owner, NWM_REQ_TEXT, &t, sizeof(t), 0);
}

int nwm_owner_flush(UINT64 owner, UINT32 win) {
  nwm_win_t r;

  r.win = win;
  return nwm_kernel_request(owner, NWM_REQ_INVALIDATE, &r, sizeof(r), 0);
}

int nwm_owner_title(UINT64 owner, UINT32 win, const char *title) {
  nwm_title_t t;
  UINT32      i;

  memset(&t, 0, sizeof(t));
  t.win = win;
  if (title != 0) {
    for (i = 0; i + 1u < NWM_TITLE_MAX && title[i] != '\0'; i++) {
      t.title[i] = title[i];
    }
  }
  return nwm_kernel_request(owner, NWM_REQ_TITLE, &t, sizeof(t), 0);
}

int nwm_owner_move(UINT64 owner, UINT32 win, INT32 x, INT32 y) {
  nwm_move_t m;

  memset(&m, 0, sizeof(m));
  m.win = win;
  m.x = x;
  m.y = y;
  return nwm_kernel_request(owner, NWM_REQ_MOVE, &m, sizeof(m), 0);
}

int nwm_owner_resize(UINT64 owner, UINT32 win, INT32 w, INT32 h) {
  nwm_resize_t r;

  memset(&r, 0, sizeof(r));
  r.win = win;
  r.w = w;
  r.h = h;
  return nwm_kernel_request(owner, NWM_REQ_RESIZE, &r, sizeof(r), 0);
}

int nwm_owner_focus(UINT64 owner, UINT32 win) {
  nwm_win_t r;

  (void)owner;
  r.win = win;
  return nwm_kernel_request(owner, NWM_REQ_FOCUS, &r, sizeof(r), 0);
}

int nwm_owner_client(UINT32 win, INT32 *w, INT32 *h) {
  nwm_window_t *v = win_get(win);
  nd_rect_t     cr;

  if (v == 0) {
    return NWM_EBADWIN;
  }
  cr = client_rect(v);
  if (w != 0) {
    *w = cr.w;
  }
  if (h != 0) {
    *h = cr.h;
  }
  return NWM_OK;
}

int nwm_owner_rect(UINT32 win, INT32 *x, INT32 *y, INT32 *w, INT32 *h) {
  nwm_window_t *v = win_get(win);

  if (v == 0) {
    return NWM_EBADWIN;
  }
  if (x != 0) {
    *x = v->rect.x;
  }
  if (y != 0) {
    *y = v->rect.y;
  }
  if (w != 0) {
    *w = v->rect.w;
  }
  if (h != 0) {
    *h = v->rect.h;
  }
  return NWM_OK;
}

#else /* !CONFIG_NOVUS_WM */

void nwm_init(void) {}
void nwm_tick(void) {}
void nwm_repaint_all(void) {}
int nwm_selftest(void) { return 1; }
int nwm_activate_owner(UINT64 owner) { (void)owner; return 0; }
int nwm_owner_create(UINT64 owner, const char *title, INT32 x, INT32 y,
                     INT32 w, INT32 h, UINT32 *win) {
  (void)owner; (void)title; (void)x; (void)y; (void)w; (void)h; (void)win;
  return NWM_EBADWIN;
}
int nwm_owner_destroy(UINT64 owner, UINT32 win) { (void)owner; (void)win; return NWM_EBADWIN; }
int nwm_owner_clear(UINT64 owner, UINT32 win) { (void)owner; (void)win; return NWM_EBADWIN; }
int nwm_owner_shape(UINT64 owner, UINT32 win, UINT8 op, INT16 x, INT16 y,
                    INT16 w, INT16 h, UINT32 color) {
  (void)owner; (void)win; (void)op; (void)x; (void)y; (void)w; (void)h; (void)color;
  return NWM_EBADWIN;
}
int nwm_owner_text(UINT64 owner, UINT32 win, INT16 x, INT16 y, UINT8 scale,
                   const char *text, UINT32 len, UINT32 color) {
  (void)owner; (void)win; (void)x; (void)y; (void)scale; (void)text; (void)len;
  (void)color;
  return NWM_EBADWIN;
}
int nwm_owner_flush(UINT64 owner, UINT32 win) { (void)owner; (void)win; return NWM_EBADWIN; }
int nwm_owner_title(UINT64 owner, UINT32 win, const char *title) {
  (void)owner; (void)win; (void)title;
  return NWM_EBADWIN;
}
int nwm_owner_client(UINT32 win, INT32 *w, INT32 *h) {
  (void)win; (void)w; (void)h;
  return NWM_EBADWIN;
}
int nwm_owner_move(UINT64 owner, UINT32 win, INT32 x, INT32 y) {
  (void)owner; (void)win; (void)x; (void)y;
  return NWM_EBADWIN;
}
int nwm_owner_resize(UINT64 owner, UINT32 win, INT32 w, INT32 h) {
  (void)owner; (void)win; (void)w; (void)h;
  return NWM_EBADWIN;
}
int nwm_owner_focus(UINT64 owner, UINT32 win) {
  (void)owner; (void)win;
  return NWM_EBADWIN;
}
int nwm_owner_rect(UINT32 win, INT32 *x, INT32 *y, INT32 *w, INT32 *h) {
  (void)win; (void)x; (void)y; (void)w; (void)h;
  return NWM_EBADWIN;
}
void nwm_request_shutdown(void) {}
int nwm_shutdown_active(void) { return 0; }

#endif /* CONFIG_NOVUS_WM */
