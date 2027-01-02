/**
 * Novus OS - notification center core (runtime queue, history, per-app permissions).
 *
 * Pure state/logic, no VFS or UI dependency: the shell paints the popups and
 * the center card, sysinfo exposes it to ring-3 apps, and notify_cfg persists
 * the per-app permission table. Keeping the rules here means the popup and
 * history edge cases are exercised by a host test instead of only on screen.
 */
#ifndef NOVUS_ND_NOTIFY_H
#define NOVUS_ND_NOTIFY_H

#include "uefi.h"

#define ND_NOTIFY_APP_COUNT      10u
#define ND_NOTIFY_HISTORY_MAX    32u
#define ND_NOTIFY_POPUP_MAX      4u
#define ND_NOTIFY_TITLE_MAX      44u
#define ND_NOTIFY_BODY_MAX       64u
#define ND_NOTIFY_POPUP_TICKS    500u /* 5 s at the 100 Hz shell tick */

/* Per-app notification permission. */
#define ND_NOTIFY_PERM_ALLOW     0u /* popup + history */
#define ND_NOTIFY_PERM_SILENT    1u /* history only, no popup */
#define ND_NOTIFY_PERM_DENY      2u /* drop completely */

/* Post result. */
#define ND_NOTIFY_OK             0u /* queued history + popup */
#define ND_NOTIFY_SILENT         1u /* queued history only */
#define ND_NOTIFY_DENIED         2u /* blocked by app permission */
#define ND_NOTIFY_EINVAL         3u /* bad app id / empty content */

typedef struct {
  UINT16 id;
  UINT8  app;
  UINT8  read;              /* 0 unread, 1 read */
  UINT16 time_hm;           /* hours * 60 + minutes; 0xFFFF unknown */
  UINT8  level;
  UINT8  pad;
  char   title[ND_NOTIFY_TITLE_MAX];
  char   body[ND_NOTIFY_BODY_MAX];
} nd_notify_t;

typedef struct {
  UINT32 expire_tick;
  UINT16 id;
  UINT8  app;
  UINT8  pad;
  UINT16 time_hm;
  UINT16 pad2;
  char   title[ND_NOTIFY_TITLE_MAX];
  char   body[ND_NOTIFY_BODY_MAX];
} nd_notify_popup_t;

/* Reset every queue/table to empty/all-allow. Called once at boot before the
 * persisted permission table is loaded. */
void nd_notify_init(void);

UINT32 nd_notify_version(void);

/* Per-app permission table. */
UINT32 nd_notify_app_count(void);
const char *nd_notify_app_key(UINT32 app);
const char *nd_notify_app_zh(UINT32 app);
const char *nd_notify_app_en(UINT32 app);
UINT8 nd_notify_perm(UINT32 app);
int nd_notify_set_perm(UINT32 app, UINT8 mode); /* 1 changed, 0 same, -1 bad */
int nd_notify_perm_reset(void);                /* 1 changed, 0 already default */

/* Post a notification. title/body are copied and UTF-8-truncated safely. */
UINT8 nd_notify_post(UINT32 app, const char *title, const char *body,
                     UINT16 time_hm, UINT32 now_tick);

/* History: index 0 is the newest entry. */
UINT32 nd_notify_history_count(void);
UINT32 nd_notify_unread(void);
UINT32 nd_notify_unread_for_app(UINT32 app);
const nd_notify_t *nd_notify_history_get(UINT32 index);
int nd_notify_mark_read(UINT16 id); /* 1 changed, 0 not found/already read */
int nd_notify_mark_all_read(void);  /* 1 changed */
void nd_notify_clear_history(void);

/* Popup queue: index 0 is the one currently on screen. */
void nd_notify_tick(UINT32 now_tick);
UINT32 nd_notify_popup_count(void);
const nd_notify_popup_t *nd_notify_popup_at(UINT32 index);
void nd_notify_popup_dismiss(void);
void nd_notify_popup_clear(void);

/* Format time_hm as "HH:MM"; unknown becomes "--:--". */
void nd_notify_format_time(UINT16 time_hm, char out[8]);

#endif /* NOVUS_ND_NOTIFY_H */
