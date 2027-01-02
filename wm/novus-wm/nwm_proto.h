/**
 * Novus OS - Novus-WM IPC protocol, version 2.0 (surface redirection).
 *
 * One wire format for every GUI client: a 32-byte kernel-stamped header
 * (kernel/ipc.h) followed by one of the fixed payloads below. Requests go
 * to the well-known port "nwm"; the WM answers on the sender's inbox and
 * pushes events to the owner of the window they concern.
 *
 * Why fixed payloads and not a pixel buffer: the client and the WM are in
 * different address spaces, and M6 keeps the protocol copy-based - a
 * client describes what its window contains (fills, frames, lines) and
 * the WM replays that list into the compositor, clipped to the window.
 * Nothing is shared, nothing can be drawn outside a window, and a client
 * that dies leaves no pointer behind. A shared-memory path is the next
 * step and does not change these message types.
 *
 * All structs are packed and passed as raw payload bytes; both sides
 * compile this one header, so there is no marshalling layer to drift.
 */

#ifndef NOVUS_NWM_PROTO_H
#define NOVUS_NWM_PROTO_H

#include "uefi.h"

#define NWM_PROTO_VERSION 0x00020000u /* 2.0: surface redirection / Mini-DWM */
#define NWM_PORT_NAME     "nwm"
#define NWM_PID_SHELL     0ull /* the desktop itself: no inbox, local call */

/* Ten windows: the seven built-in applications, the shell, and the device
 * manager's modal property sheet on top of its own window. */
#define NWM_MAX_WINDOWS 10
#define NWM_MAX_CMDS    7  /* (IPC_PAYLOAD_MAX - 8) / 16 */
/* Per-window display list, v1.1. 40/48 was sized for a toolbar and a dozen
 * list rows; the device manager needs a tree of twenty rows plus a property
 * sheet of five tabs, so the budget grew - the cost is BSS (a shape is 20
 * bytes, a text run 112), not IPC traffic, and clients are still expected
 * to keep a frame small because every item is one message. */
#define NWM_MAX_SHAPES  120
#define NWM_MAX_TEXTS   160
#define NWM_TEXT_MAX    96
#define NWM_TITLE_MAX   24
#define NWM_TITLE_H     32

/* ---- message types ---------------------------------------------------- */

/* Requests: client -> WM. */
#define NWM_REQ_CREATE   0x0101u
#define NWM_REQ_DESTROY  0x0102u
#define NWM_REQ_MOVE     0x0103u
#define NWM_REQ_RESIZE   0x0104u
#define NWM_REQ_RAISE    0x0105u
#define NWM_REQ_MINIMIZE 0x0106u
#define NWM_REQ_MAXIMIZE 0x0107u
#define NWM_REQ_RESTORE  0x0108u
#define NWM_REQ_FOCUS    0x0109u
#define NWM_REQ_DRAW     0x010Au
#define NWM_REQ_TITLE    0x010Bu
#define NWM_REQ_EFFECT   0x010Cu
/* v1.1: a window's content is a list of shapes and text runs. CLEAR
 * empties it, SHAPE and TEXT append one item each. Small messages on
 * purpose: the payload limit is 128 bytes, and one item per message keeps
 * every field inside it without a shared buffer. */
#define NWM_REQ_CLEAR    0x010Du
#define NWM_REQ_SHAPE    0x010Eu
#define NWM_REQ_TEXT     0x010Fu
/* Redraw the whole client area from the display list. A client that builds
 * a full frame in one burst ends with this, so the frame is composited
 * once with every item present instead of one rectangle per message. */
#define NWM_REQ_INVALIDATE 0x0110u

/* v2 (Mini-DWM) surface redirection. These extend the protocol without
 * changing any v1.x message: an old client keeps using display lists, a v2
 * client allocates a vidmem object with SYS_VMEM_ALLOC and hands the WM only
 * a handle + geometry, so no pixels cross the IPC boundary. */
#define NWM_REQ_SURFACE_CREATE  0x0111u /* attach a vidmem object to a window */
#define NWM_REQ_SURFACE_DESTROY 0x0112u /* detach it */
#define NWM_REQ_FLIP_PRESENT    0x0113u /* zero-copy: new front buffer handle */
#define NWM_REQ_BLT_SUBMIT      0x0114u /* compat: window content -> flip */
#define NWM_REQ_SET_EXCLUSIVE   0x0115u /* full-screen lease of a CRTC */
#define NWM_REQ_THUMBNAIL       0x0116u /* request a window thumbnail handle */
/* Screen / window / region capture into a caller-owned vidmem object, and
 * window enumeration for a capture target chooser. The caller owns the
 * destination object (SYS_VMEM_ALLOC), so pixels never cross IPC. */
#define NWM_REQ_CAPTURE         0x0117u /* capture composited pixels */
#define NWM_REQ_WINLIST         0x0118u /* one window descriptor per request */

/* Replies: WM -> requester's inbox, flagged IPC_F_REPLY. */
#define NWM_RSP_OK  0x0001u
#define NWM_RSP_ERR 0x0002u
#define NWM_RSP_CAPTURE  0x0003u /* nwm_capture_rsp_t */
#define NWM_RSP_WINLIST  0x0004u /* nwm_winlist_rsp_t */

/* Capture modes. SCREEN and REGION hide the caller's own windows so the
 * capture tool is not in its own shot; WINDOW isolates one target window. */
#define NWM_CAP_SCREEN 0u
#define NWM_CAP_WINDOW 1u
#define NWM_CAP_REGION 2u
#define NWM_CAP_F_INCLUDE_CALLER 1u /* keep the caller's windows visible */

/* Events: WM -> window owner. */
#define NWM_EV_CREATED 0x0201u
#define NWM_EV_MOUSE   0x0202u
#define NWM_EV_KEY     0x0203u
#define NWM_EV_FOCUS   0x0204u
#define NWM_EV_RESIZE  0x0205u
#define NWM_EV_CLOSE   0x0206u

/* Request flags. */
#define NWM_F_SYNC 0x0001u /* "reply before you go on" - the WM always replies */

/* Window flags carried in nwm_create_t.flags. A modal window takes the
 * pointer and the keyboard until it is destroyed: clicks outside it are
 * swallowed instead of reaching the window underneath, and it is drawn
 * with a close button only. */
#define NWM_F_CREATE_MODAL 0x0001u

/* ---- request payloads ------------------------------------------------- */

typedef struct {
  UINT32 win;   /* 0 = assign one */
  INT32  x, y;  /* frame position */
  INT32  w, h;  /* frame size, title bar included */
  UINT16 flags;
  UINT16 pad;
  char   title[NWM_TITLE_MAX];
} nwm_create_t;

typedef struct {
  UINT32 win;
  INT32  x, y;
} nwm_move_t;

typedef struct {
  UINT32 win;
  INT32  w, h;
} nwm_resize_t;

typedef struct {
  UINT32 win;
} nwm_win_t;

typedef struct {
  UINT32 win;
  char   title[NWM_TITLE_MAX];
} nwm_title_t;

typedef struct {
  UINT32 win;
  UINT8  alpha; /* 0 = invisible, 255 = opaque (window fade effect) */
  UINT8  pad[3];
} nwm_effect_t;

/* One drawing command, 16 bytes. Coordinates are window-local, i.e.
 * relative to the top-left of the client area. */
typedef struct {
  UINT8  op; /* NWM_OP_* */
  UINT8  pad;
  INT16  x, y, w, h;
  UINT16 pad2;
  UINT32 color; /* 0x00RRGGBB */
} nwm_cmd_t;

#define NWM_OP_FILL   1u /* filled rectangle */
#define NWM_OP_FRAME  2u /* rectangle outline, `h` = thickness */
#define NWM_OP_HLINE  3u
#define NWM_OP_VLINE  4u
#define NWM_OP_CIRCLE 5u /* outline, radius = w */
/* v1.2: rounded rectangles. `pad` carries the corner radius for both;
 * ROUND_FRAME keeps `h` as the stroke thickness. Cards, pill buttons and
 * the installer's step badges need them, and four 1-px lines per corner
 * would blow the 40-shape budget. */
#define NWM_OP_ROUND_FILL  6u
#define NWM_OP_ROUND_FRAME 7u
/* v1.3: the two shapes a windowed program draws with a pen. LINE runs from
 * (x,y) to (x+w,y+h), so a straight segment of any slope costs one shape
 * instead of a staircase of FILLs. ELLIPSE is centred on (x,y) with radii
 * w and h; ELLIPSE_FILL paints the interior too, which is the order GDI
 * needs for Ellipse (brush first, then the pen outline on top). */
#define NWM_OP_LINE         8u
#define NWM_OP_ELLIPSE      9u
#define NWM_OP_ELLIPSE_FILL 10u

/* One shape in the v1.1 display list. `pad` is the corner radius for the
 * v1.2 rounded ops and zero otherwise. `seq` is stamped by the compositor
 * when the command arrives so the frame replays in the order the program
 * submitted it: a layer that paints a menu over a client has to be able to
 * cover text the client drew earlier in the same frame. */
typedef struct {
  UINT32 win;
  UINT8  op; /* NWM_OP_* */
  UINT8  pad;
  INT16  x, y, w, h;
  UINT32 color;
  UINT16 seq;
  UINT16 pad3;
} nwm_shape_t;

/* One text run. `scale` 1 is 5x7, 2 is double; coordinates are relative
 * to the client area, `len` is the number of bytes actually used.
 *
 * `flags` was padding until v1.4 and still reads as zero from any client
 * that does not send it (the WM memsets the struct and copies what arrived),
 * so an upright run needs no changes. */
typedef struct {
  UINT32 win;
  INT16  x, y;
  UINT8  scale;
  UINT8  len;
  UINT32 color;
  char   text[NWM_TEXT_MAX];
  UINT16 seq;
  UINT16 flags;
} nwm_text_t;

/* NWM_TEXT_ITALIC leans the glyphs (see nd_text_slant). Advances never
 * change, so a client may mark any run without re-measuring its layout. */
#define NWM_TEXT_ITALIC 0x0001u

typedef struct {
  UINT32    win;
  UINT16    count;
  UINT16    pad;
  nwm_cmd_t cmd[NWM_MAX_CMDS];
} nwm_draw_t;

/* ---- v2 surface-redirection payloads (Mini-DWM) ----------------------- */

#define NWM_SURFACE_FIT 1u /* fit packed ARGB below client-local y */

/* Attach a vidmem object as a window's redirected surface. v2 windows draw
 * into the object directly; the WM only stores the handle and geometry. */
typedef struct {
  UINT32 win;
  UINT32 handle;      /* vidmem object handle from SYS_VMEM_ALLOC */
  INT32  x, y;        /* client-area local position of the surface */
  UINT32 w, h;        /* surface size in pixels */
  UINT32 flags;       /* VIDMEM flag mirror / future use */
  UINT32 pad;
} nwm_surface_t;

/* Flip: hand the WM a new front-buffer handle for the window's surface. The
 * old handle's reference is released by the WM after the next present. */
typedef struct {
  UINT32 win;
  UINT32 handle;      /* new front buffer (0 = keep current) */
  UINT32 pad[2];
} nwm_flip_t;

/* Compatibility Blt: a legacy display-list window asks the WM to copy its
 * committed client area into a WM-managed vidmem object so the new compositor
 * can treat it like any other layer. */
typedef struct {
  UINT32 win;
  UINT32 handle;      /* destination object (0 = WM allocates one) */
  UINT32 pad[2];
} nwm_blt_t;

/* Full-screen exclusive lease of an output. */
typedef struct {
  UINT32 crtc;
  UINT32 handle;      /* 0 = release */
  UINT32 pad[2];
} nwm_exclusive_t;

/* Thumbnail request: replay a window's current surface into `handle`. */
typedef struct {
  UINT32 win;
  UINT32 handle;      /* destination object */
  UINT32 w, h;        /* requested thumbnail size */
} nwm_thumb_t;

/* Capture request. `handle` is a vidmem object owned by the caller (or
 * granted to it) large enough for w*h*4 bytes of 0xAARRGGBB pixels.
 * SCREEN ignores x/y/w/h (full primary canvas); REGION uses x/y/w/h in
 * screen coordinates clipped to the canvas; WINDOW uses `target` and
 * returns that window's frame rectangle. The WM sends nwm_capture_rsp_t
 * with the clipped origin and actual pixel dimensions written. */
typedef struct {
  UINT32 handle;
  UINT32 mode;   /* NWM_CAP_* */
  UINT32 target; /* window id for NWM_CAP_WINDOW */
  UINT32 flags;  /* NWM_CAP_F_* */
  INT32  x, y, w, h;
} nwm_capture_t;

typedef struct {
  INT32  status; /* 0 ok, negative = NWM_E* */
  UINT32 x, y;   /* top-left in screen coordinates */
  UINT32 width, height; /* pixels written (row major, 0xAARRGGBB) */
  UINT32 stride; /* pixels per row (= width) */
  UINT32 pad;
} nwm_capture_rsp_t;

/* Window enumeration: index 0 is the top-most window. `total` is the
 * number of open windows; an index past the end returns status NWM_EBADREQ.
 */
typedef struct {
  UINT32 index;
} nwm_winlist_req_t;

typedef struct {
  UINT32 win;
  UINT32 owner;
  INT32  x, y, w, h;
  UINT32 state;  /* 0 normal, 1 minimized, 2 maximized */
  char   title[NWM_TITLE_MAX];
} nwm_wininfo_t;

typedef struct {
  UINT32 total;
  INT32  status;
  UINT32 pad;
  nwm_wininfo_t info;
} nwm_winlist_rsp_t;

/* ---- reply and event payloads ----------------------------------------- */

typedef struct {
  UINT32 win;
  INT32  status; /* 0 ok, negative = -NWM_E* */
} nwm_rsp_t;

typedef struct {
  UINT32 win;
  INT32  x, y;      /* client-area local */
  UINT8  type;      /* ND_EV_MOUSE_* or ND_EV_WHEEL */
  UINT8  button;
  UINT8  mods;
  INT8   wheel;     /* ND_EV_WHEEL only: notches, + is away from the user */
} nwm_ev_mouse_t;

typedef struct {
  UINT32 win;
  UINT32 key;
  UINT8  mods;
  UINT8  pad[3];
} nwm_ev_key_t;

typedef struct {
  UINT32 win;
  UINT32 focused;
} nwm_ev_focus_t;

typedef struct {
  UINT32 win;
  INT32  w, h;
} nwm_ev_resize_t;

/* ---- error codes carried in nwm_rsp_t.status -------------------------- */

#define NWM_OK         0
#define NWM_EBADWIN  (-1)
#define NWM_EBADREQ  (-2)
#define NWM_EFULL    (-3) /* window table full */
#define NWM_EDENIED  (-4) /* the window belongs to another process */
#define NWM_EBADPAY  (-5)

#endif /* NOVUS_NWM_PROTO_H */
