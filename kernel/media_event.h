/**
 * Novus OS - media hotplug event queue.
 *
 * A tiny, self-contained ring shared by the mount layer (producer) and the
 * desktop shell (consumer). It lives outside kernel/mountcfg.c so the shell
 * and host-side display tests do not have to link the whole file system
 * stack just to read a toast message.
 *
 * Producers never block: when the queue is full the oldest event is dropped
 * so the newest hotplug state (a freshly plugged or pulled stick) is always
 * what the user sees.
 */
#ifndef NOVUS_MEDIA_EVENT_H
#define NOVUS_MEDIA_EVENT_H

#include "kernel.h"

#ifndef NULL
#define NULL ((void *)0)
#endif

#define MEDIA_EVENT_MAX 8u

/* Event kinds. */
#define MEDIA_EVT_NONE      0u
#define MEDIA_EVT_MOUNTED   1u /* volume mounted (readonly flag says ro/rw) */
#define MEDIA_EVT_UNMOUNTED 2u /* clean unmount (user or deferred release) */
#define MEDIA_EVT_REMOVED   3u /* medium pulled; busy=1 if it had to stay ro */
#define MEDIA_EVT_FAILED    4u /* auto-mount could not publish the volume */

/* Failed reasons (MEDIA_EVT_FAILED). */
#define MEDIA_REASON_NONE         0u
#define MEDIA_REASON_UNRECOGNISED 1u /* no supported file system found */
#define MEDIA_REASON_NO_SLOT      2u /* no free VFS mount/back-end slot */
#define MEDIA_REASON_NO_POINT     3u /* no matching /media/usbN or cdromN */
#define MEDIA_REASON_MOUNT_FAIL   4u /* back end refused the mount */

typedef struct media_event {
  UINT32 kind;
  UINT32 reason;
  UINT8  readonly;
  UINT8  busy;
  UINT8  pad[2];
  char   path[64];
  char   dev[16];
  char   fstype[12];
} media_event_t;

/* Reset the queue (boot init and host tests). */
void media_event_reset(void);

/* Append one event, overwriting the oldest when full. */
void media_event_push(const media_event_t *ev);

/* Pop the oldest event. Returns 1 when `out` was filled, 0 when empty. */
int media_event_next(media_event_t *out);

/* Number of events waiting to be consumed. */
UINT32 media_event_count(void);

#endif /* NOVUS_MEDIA_EVENT_H */
