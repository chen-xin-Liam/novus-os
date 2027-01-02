/**
 * Novus OS - notification center core.
 */
#include "nd_notify.h"

#include "string.h"

typedef struct {
  const char *key;
  const char *zh;
  const char *en;
} nd_notify_app_info_t;

static const nd_notify_app_info_t g_apps[ND_NOTIFY_APP_COUNT] = {
    {"system",   "系统",       "System"},
    {"fileman",  "文件管理器", "File Manager"},
    {"taskman",  "任务管理器", "Task Manager"},
    {"settings", "设置",       "Settings"},
    {"netman",   "网络管理",   "Network"},
    {"nsh",      "终端",       "Terminal"},
    {"devmgmt",  "设备管理器", "Device Manager"},
    {"browser",  "浏览器",     "Browser"},
    {"install",  "安装程序",   "Installer"},
    {"novusd",   "安全中心",   "Security"},
};

static nd_notify_t       g_hist[ND_NOTIFY_HISTORY_MAX];
static UINT32            g_head;
static UINT32            g_count;
static nd_notify_popup_t g_pop[ND_NOTIFY_POPUP_MAX];
static UINT32            g_pop_count;
static UINT8             g_perm[ND_NOTIFY_APP_COUNT];
static UINT16            g_next_id = 1u;
static UINT32            g_version = 1u;

static void bump_version(void) {
  g_version++;
  if (g_version == 0u) {
    g_version = 1u;
  }
}

/* Copy at most cap-1 bytes without splitting a UTF-8 sequence. */
static void copy_text(char *dst, UINT32 cap, const char *src) {
  UINT32 n = 0;

  if (cap == 0u) {
    return;
  }
  if (dst == 0) {
    return;
  }
  dst[0] = 0;
  if (src == 0) {
    return;
  }
  while (src[n] != 0 && n + 1u < cap) {
    UINT8 c = (UINT8)src[n];
    UINT32 len = 1u;
    UINT32 k;

    if ((c & 0xE0u) == 0xC0u) {
      len = 2u;
    } else if ((c & 0xF0u) == 0xE0u) {
      len = 3u;
    } else if ((c & 0xF8u) == 0xF0u) {
      len = 4u;
    }
    if (n + len >= cap) {
      break;
    }
    for (k = 0u; k < len; k++) {
      if (src[n + k] == 0) {
        break;
      }
    }
    if (k < len) {
      len = k;
    }
    for (k = 0u; k < len; k++) {
      dst[n + k] = src[n + k];
    }
    n += len;
  }
  dst[n] = 0;
}

void nd_notify_init(void) {
  UINT32 i;

  memset(g_hist, 0, sizeof(g_hist));
  memset(g_pop, 0, sizeof(g_pop));
  g_head = 0;
  g_count = 0;
  g_pop_count = 0;
  g_next_id = 1u;
  for (i = 0u; i < ND_NOTIFY_APP_COUNT; i++) {
    g_perm[i] = ND_NOTIFY_PERM_ALLOW;
  }
  g_version = 1u;
}

UINT32 nd_notify_version(void) {
  return g_version;
}

UINT32 nd_notify_app_count(void) {
  return ND_NOTIFY_APP_COUNT;
}

const char *nd_notify_app_key(UINT32 app) {
  return app < ND_NOTIFY_APP_COUNT ? g_apps[app].key : "";
}

const char *nd_notify_app_zh(UINT32 app) {
  return app < ND_NOTIFY_APP_COUNT ? g_apps[app].zh : "";
}

const char *nd_notify_app_en(UINT32 app) {
  return app < ND_NOTIFY_APP_COUNT ? g_apps[app].en : "";
}

UINT8 nd_notify_perm(UINT32 app) {
  return app < ND_NOTIFY_APP_COUNT ? g_perm[app] : ND_NOTIFY_PERM_DENY;
}

int nd_notify_set_perm(UINT32 app, UINT8 mode) {
  if (app >= ND_NOTIFY_APP_COUNT || mode > ND_NOTIFY_PERM_DENY) {
    return -1;
  }
  if (g_perm[app] == mode) {
    return 0;
  }
  g_perm[app] = mode;
  bump_version();
  return 1;
}

int nd_notify_perm_reset(void) {
  UINT32 i;
  int changed = 0;

  for (i = 0u; i < ND_NOTIFY_APP_COUNT; i++) {
    if (g_perm[i] != ND_NOTIFY_PERM_ALLOW) {
      g_perm[i] = ND_NOTIFY_PERM_ALLOW;
      changed = 1;
    }
  }
  if (changed) {
    bump_version();
  }
  return changed;
}

static void popup_push(const nd_notify_t *n, UINT32 expire_tick) {
  nd_notify_popup_t *p;

  if (g_pop_count >= ND_NOTIFY_POPUP_MAX) {
    /* Drop the oldest popup so the newest notification is always the one
     * that gets on screen, while its history entry stays intact. */
    UINT32 i;

    for (i = 1u; i < g_pop_count; i++) {
      g_pop[i - 1u] = g_pop[i];
    }
    g_pop_count--;
  }
  p = &g_pop[g_pop_count];
  memset(p, 0, sizeof(*p));
  p->expire_tick = expire_tick;
  p->id = n->id;
  p->app = n->app;
  p->time_hm = n->time_hm;
  copy_text(p->title, sizeof(p->title), n->title);
  copy_text(p->body, sizeof(p->body), n->body);
  g_pop_count++;
}

UINT8 nd_notify_post(UINT32 app, const char *title, const char *body,
                     UINT16 time_hm, UINT32 now_tick) {
  nd_notify_t n;
  UINT32 slot;
  UINT8 perm;

  if (app >= ND_NOTIFY_APP_COUNT) {
    return ND_NOTIFY_EINVAL;
  }
  if ((title == 0 || title[0] == 0) && (body == 0 || body[0] == 0)) {
    return ND_NOTIFY_EINVAL;
  }
  perm = g_perm[app];
  if (perm == ND_NOTIFY_PERM_DENY) {
    return ND_NOTIFY_DENIED;
  }
  memset(&n, 0, sizeof(n));
  n.id = g_next_id++;
  if (g_next_id == 0u) {
    g_next_id = 1u;
  }
  n.app = (UINT8)app;
  n.read = 0u;
  n.time_hm = time_hm;
  n.level = 0u;
  copy_text(n.title, sizeof(n.title), title);
  copy_text(n.body, sizeof(n.body), body);

  slot = (g_head + 1u) % ND_NOTIFY_HISTORY_MAX;
  g_hist[slot] = n;
  g_head = slot;
  if (g_count < ND_NOTIFY_HISTORY_MAX) {
    g_count++;
  }

  if (perm == ND_NOTIFY_PERM_ALLOW) {
    popup_push(&n, now_tick + ND_NOTIFY_POPUP_TICKS);
    bump_version();
    return ND_NOTIFY_OK;
  }
  bump_version();
  return ND_NOTIFY_SILENT;
}

UINT32 nd_notify_history_count(void) {
  return g_count;
}

UINT32 nd_notify_unread(void) {
  UINT32 i;
  UINT32 unread = 0u;

  for (i = 0u; i < g_count; i++) {
    const nd_notify_t *n = nd_notify_history_get(i);

    if (n != 0 && n->read == 0u) {
      unread++;
    }
  }
  return unread;
}

UINT32 nd_notify_unread_for_app(UINT32 app) {
  UINT32 i;
  UINT32 unread = 0u;

  if (app >= ND_NOTIFY_APP_COUNT) {
    return 0u;
  }
  for (i = 0u; i < g_count; i++) {
    const nd_notify_t *n = nd_notify_history_get(i);

    if (n != 0 && n->app == app && n->read == 0u) {
      unread++;
    }
  }
  return unread;
}

const nd_notify_t *nd_notify_history_get(UINT32 index) {
  UINT32 slot;

  if (index >= g_count) {
    return 0;
  }
  slot = (g_head + ND_NOTIFY_HISTORY_MAX - (index % ND_NOTIFY_HISTORY_MAX)) %
         ND_NOTIFY_HISTORY_MAX;
  return &g_hist[slot];
}

int nd_notify_mark_read(UINT16 id) {
  UINT32 i;

  for (i = 0u; i < g_count; i++) {
    nd_notify_t *n = &g_hist[(g_head + ND_NOTIFY_HISTORY_MAX - i) %
                             ND_NOTIFY_HISTORY_MAX];

    if (n->id == id) {
      if (n->read != 0u) {
        return 0;
      }
      n->read = 1u;
      bump_version();
      return 1;
    }
  }
  return 0;
}

int nd_notify_mark_all_read(void) {
  UINT32 i;
  int changed = 0;

  for (i = 0u; i < g_count; i++) {
    nd_notify_t *n = &g_hist[(g_head + ND_NOTIFY_HISTORY_MAX - i) %
                             ND_NOTIFY_HISTORY_MAX];

    if (n->read == 0u) {
      n->read = 1u;
      changed = 1;
    }
  }
  if (changed) {
    bump_version();
  }
  return changed;
}

void nd_notify_clear_history(void) {
  if (g_count == 0u && g_pop_count == 0u) {
    return;
  }
  memset(g_hist, 0, sizeof(g_hist));
  memset(g_pop, 0, sizeof(g_pop));
  g_head = 0;
  g_count = 0;
  g_pop_count = 0;
  bump_version();
}

void nd_notify_tick(UINT32 now_tick) {
  UINT32 removed = 0u;

  while (g_pop_count > 0u) {
    if ((INT32)(now_tick - g_pop[0].expire_tick) < 0) {
      break;
    }
    g_pop[0] = g_pop[1]; /* harmless copy when it was the last one */
    if (g_pop_count > 1u) {
      UINT32 i;

      for (i = 1u; i + 1u < g_pop_count; i++) {
        g_pop[i] = g_pop[i + 1u];
      }
    }
    g_pop_count--;
    removed = 1u;
  }
  if (removed) {
    bump_version();
  }
}

UINT32 nd_notify_popup_count(void) {
  return g_pop_count;
}

const nd_notify_popup_t *nd_notify_popup_at(UINT32 index) {
  return index < g_pop_count ? &g_pop[index] : 0;
}

void nd_notify_popup_dismiss(void) {
  UINT32 i;

  if (g_pop_count == 0u) {
    return;
  }
  for (i = 1u; i < g_pop_count; i++) {
    g_pop[i - 1u] = g_pop[i];
  }
  g_pop_count--;
  bump_version();
}

void nd_notify_popup_clear(void) {
  if (g_pop_count == 0u) {
    return;
  }
  g_pop_count = 0;
  bump_version();
}

void nd_notify_format_time(UINT16 time_hm, char out[8]) {
  UINT32 h;
  UINT32 m;

  if (out == 0) {
    return;
  }
  if (time_hm == 0xFFFFu || time_hm >= 24u * 60u) {
    out[0] = '-';
    out[1] = '-';
    out[2] = ':';
    out[3] = '-';
    out[4] = '-';
    out[5] = 0;
    return;
  }
  h = (UINT32)time_hm / 60u;
  m = (UINT32)time_hm % 60u;
  out[0] = (char)('0' + (h / 10u));
  out[1] = (char)('0' + (h % 10u));
  out[2] = ':';
  out[3] = (char)('0' + (m / 10u));
  out[4] = (char)('0' + (m % 10u));
  out[5] = 0;
}
