/**
 * Novus OS - media hotplug event queue (see media_event.h).
 */
#include "media_event.h"

static media_event_t g_media_events[MEDIA_EVENT_MAX];
static UINT32        g_media_head;
static UINT32        g_media_tail;
static UINT32        g_media_used;

void media_event_reset(void) {
  memset(g_media_events, 0, sizeof(g_media_events));
  g_media_head = 0;
  g_media_tail = 0;
  g_media_used = 0;
}

void media_event_push(const media_event_t *ev) {
  if (ev == NULL) {
    return;
  }
  if (g_media_used >= MEDIA_EVENT_MAX) {
    /* Drop the oldest so a burst never hides the latest plug/pull. */
    g_media_head = (g_media_head + 1u) % MEDIA_EVENT_MAX;
    g_media_used--;
  }
  g_media_events[g_media_tail] = *ev;
  g_media_tail = (g_media_tail + 1u) % MEDIA_EVENT_MAX;
  g_media_used++;
}

int media_event_next(media_event_t *out) {
  if (g_media_used == 0u) {
    return 0;
  }
  if (out != NULL) {
    *out = g_media_events[g_media_head];
  }
  g_media_head = (g_media_head + 1u) % MEDIA_EVENT_MAX;
  g_media_used--;
  return 1;
}

UINT32 media_event_count(void) {
  return g_media_used;
}
