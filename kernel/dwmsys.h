/**
 * Novus OS - Mini-DWM display syscall ABI (shared kernel / user contract).
 *
 * Syscall numbers live in the 28-39 free range of trap.c (1-27, 40=win32,
 * 60=exit are taken). Only handles and small descriptors cross this boundary:
 * pixels stay in vidmem objects mapped into both address spaces, so a Present
 * never copies a framebuffer through a syscall argument buffer.
 *
 *  28 vmem_alloc(size, flags)          -> handle (0 = error)
 *  29 vmem_free(handle)                -> 0 / -1   (drops caller's refs)
 *  30 vmem_map(handle, va, prot)       -> 0 / -1   (maps caller's space)
 *  31 vmem_grant(handle, pid)          -> 0 / -1   (owner only)
 *  32 surface_present(crtc, layers, n) -> 0 / -1
 *  33 wait_vsync(crtc)                 -> 1 synced / 0 no source / -1 bad
 *  34 set_exclusive(crtc, handle)      -> 0 / -1
 *  35 set_cursor(crtc, x, y, visible)  -> 0 / -1
 *  36 dwm_query(buf, cap)              -> bytes written / -1
 *  37 set_mode(mode)                   -> 0 / -1
 *
 * A Win32-ABI task is confined to SYS_WIN32 by the dispatcher, so it cannot
 * reach any of these.
 */

#ifndef NOVUS_DWMSYS_H
#define NOVUS_DWMSYS_H

#include "uefi.h"
#include "idt.h"

void dwm_sys_vmem_alloc(trap_frame_t *f);
void dwm_sys_vmem_free(trap_frame_t *f);
void dwm_sys_vmem_map(trap_frame_t *f);
void dwm_sys_vmem_grant(trap_frame_t *f);
void dwm_sys_surface_present(trap_frame_t *f);
void dwm_sys_wait_vsync(trap_frame_t *f);
void dwm_sys_set_exclusive(trap_frame_t *f);
void dwm_sys_set_cursor(trap_frame_t *f);
void dwm_sys_set_mode(trap_frame_t *f);
void dwm_sys_query(trap_frame_t *f);

/* The operation numbers live in svc.h: one table, one ABI. */
#include "svc.h"

#define DWM_LAYER_FLIP       0u  /* layer pixels come from a shared object */
#define DWM_LAYER_BLT        1u  /* layer was copied into the object by flt */

/* One composited layer. The compositor usually submits a single layer: the
 * fully composed frame. Multiple layers are blitted in array order.
 *
 * `stride` is the source object's row pitch in pixels. It must be supplied
 * explicitly: deriving it from the object's byte size (as an early version
 * did) yields the TOTAL pixel count, which makes every row but the first read
 * out of bounds and paints a black/garbage frame. */
typedef struct {
  UINT32 handle;
  UINT32 flags;
  INT32  x;
  INT32  y;
  UINT32 w;
  UINT32 h;
  UINT32 stride;
  UINT32 pad;
} dwm_layer_t; /* 32 bytes */

#define DWM_QUERY_MAX_OUTPUTS 4u

typedef struct {
  UINT32 mode;                       /* CRTC_MODE_CLONE / EXTEND */
  UINT32 count;                      /* number of valid entries below */
  UINT32 desktop_width;              /* logical desktop bounds (extend/clone) */
  UINT32 desktop_height;
  struct {
    UINT32 width;                    /* selected logical resolution */
    UINT32 height;
    UINT8  primary;
    UINT8  available;
    UINT8  pad[2];
    UINT32 refresh_mhz;              /* selected refresh, 0 unknown */
    INT32  x;                        /* extended-desktop layout position */
    INT32  y;
    UINT32 phys_width;               /* firmware scanout pixels */
    UINT32 phys_height;
    UINT8  enabled;                  /* compositor drives this output */
    UINT8  pad2[3];
  } out[DWM_QUERY_MAX_OUTPUTS];
} dwm_query_t;

#endif /* NOVUS_DWMSYS_H */
