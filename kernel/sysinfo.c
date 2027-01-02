/**
 * Novus OS - sysinfo service (M8).
 *
 * Runs in the timer tick next to the WM: drain a few requests, answer
 * them from kernel state, drop nothing. Every answer is one IPC message;
 * lists are paged so the payload stays under the 128-byte limit.
 */

#include "kernel.h"
#include "ipc.h"
#include "sched.h"
#include "pmm.h"
#include "apps.h"
#include "nwm.h"
#include "sched.h"
#include "sysinfo.h"
#include "shared_mem.h"
#include "novus/drm.h"
#include "devtab.h"
#include "net.h"
#include "net_firewall.h"
#include "novus/block.h"
#include "nd_theme.h"
#include "nd_dock.h"
#include "nd_notify.h"
#include "notify_cfg.h"
#include "nd.h"
#include "nd_lang.h"
#include "lang.h"
#include "terms.h"
#include "mountcfg.h"
#include "install.h"
#include "hotkey_cfg.h"
#include "nd_hotkey.h"

#if CONFIG_NOVUS_IPC && CONFIG_NOVUS_WM

static UINT64 g_port;

/* ---- built-in file tree ----------------------------------------------- */

typedef struct {
  const char *name;
  UINT8       kind;
  const char *what; /* device / virtual entries: a short description */
} sysinfo_entry_t;

static const sysinfo_entry_t g_dev[] = {
    {"fb0", SYSINFO_KIND_DEV, "framebuffer"},
    {"ps2", SYSINFO_KIND_DEV, "keyboard+mouse"},
    {"serial", SYSINFO_KIND_DEV, "com1"},
};

static UINT32 dev_count(void) {
  return (UINT32)(sizeof(g_dev) / sizeof(g_dev[0])) +
         (UINT32)blkdev_count();
}

static const sysinfo_entry_t g_proc[] = {
    {"tasks", SYSINFO_KIND_VIRT, "scheduler"},
    {"ipc", SYSINFO_KIND_VIRT, "ports"},
    {"mem", SYSINFO_KIND_VIRT, "free pages"},
};

static UINT32 dir_count(UINT8 dir) {
  switch (dir) {
  case SYSINFO_DIR_APPS:
    return apps_count();
  case SYSINFO_DIR_DEV:
    return dev_count();
  case SYSINFO_DIR_PROC:
    return (UINT32)(sizeof(g_proc) / sizeof(g_proc[0]));
  case SYSINFO_DIR_EXE:
    return apps_win32_count();
  default:
    return 0;
  }
}

/* Copy at most cap-1 bytes, backing off to a codepoint boundary so a UTF-8
 * task or application name never reaches user space half a character. */
static void copy_str(char *dst, UINT32 cap, const char *src) {
  UINT32 i = 0;

  if (cap == 0u) {
    return;
  }
  while (i + 1u < cap && src[i] != '\0') {
    dst[i] = src[i];
    i++;
  }
  if (src[i] != '\0') {
    while (i > 0u && ((UINT8)src[i] & 0xC0u) == 0x80u) {
      i--;
    }
  }
  dst[i] = '\0';
}

/* ---- replies ---------------------------------------------------------- */

static void answer(const ipc_msg_t *m, UINT16 type, const void *payload,
                   UINT32 len) {
  ipc_send(m->hdr.sender, 0, type, IPC_F_REPLY, payload, len);
}

static void rsp_err(const ipc_msg_t *m) {
  ipc_send(m->hdr.sender, 0, SYSINFO_RSP_ERR, IPC_F_REPLY, 0, 0);
}

/* ---- handlers --------------------------------------------------------- */

static void req_tasks(const ipc_msg_t *m) {
  sysinfo_tasks_rsp_t r;
  sysinfo_list_req_t  q;
  UINT32 i;
  UINT32 live = 0;
  UINT32 slot = sched_task_count();

  if (m->hdr.len < sizeof(q)) {
    rsp_err(m);
    return;
  }
  memcpy(&q, m->payload, sizeof(q));
  memset(&r, 0, sizeof(r));

  /* Count first: the client needs the total to know when to stop paging,
   * and the slot index is what makes a page stable across calls. */
  for (i = 0; i < slot; i++) {
    sched_info_t t;

    if (sched_task_info(i, &t) == 0 && t.state != 3u) {
      live++; /* state 3 = EXITED: still listed, but not alive */
    }
  }
  r.h.total = (UINT16)live;

  {
    UINT32 seen = 0;
    UINT32 out = 0;

    for (i = 0; i < slot && out < q.max && out < SYSINFO_RECS; i++) {
      sched_info_t t;

      if (sched_task_info(i, &t) != 0) {
        continue;
      }
      if (seen++ < q.index) {
        continue;
      }
      r.rec[out].pid = t.pid;
      r.rec[out].ticks = t.ticks;
      r.rec[out].exit_code = t.exit_code;
      r.rec[out].state = t.state;
      r.rec[out].slice = t.slice;
      copy_str(r.rec[out].name, sizeof(r.rec[out].name), t.name);
      out++;
    }
    r.h.n = (UINT8)out;
  }
  answer(m, SYSINFO_RSP_TASKS, &r, sizeof(r));
}

static void req_files(const ipc_msg_t *m) {
  sysinfo_files_rsp_t r;
  sysinfo_list_req_t  q;
  UINT32 n;
  UINT32 i;

  if (m->hdr.len < sizeof(q)) {
    rsp_err(m);
    return;
  }
  memcpy(&q, m->payload, sizeof(q));
  memset(&r, 0, sizeof(r));

  n = dir_count(q.dir);
  r.h.total = (UINT16)n;
  for (i = q.index; i < n && (i - q.index) < q.max && (i - q.index) < SYSINFO_RECS;
       i++) {
    UINT32 k = i - q.index;

    switch (q.dir) {
    case SYSINFO_DIR_APPS:
      copy_str(r.rec[k].name, sizeof(r.rec[k].name), apps_name(i));
      r.rec[k].size = apps_size(i);
      r.rec[k].kind = SYSINFO_KIND_APP;
      break;
    case SYSINFO_DIR_DEV:
      if (i < sizeof(g_dev) / sizeof(g_dev[0])) {
        copy_str(r.rec[k].name, sizeof(r.rec[k].name), g_dev[i].name);
        r.rec[k].kind = g_dev[i].kind;
      } else {
        UINT32 bindex = i - (UINT32)(sizeof(g_dev) / sizeof(g_dev[0]));
        blkdev_t *dev = blkdev_get_at(bindex);
        const char *logical = mountcfg_logical_name(bindex);

        if (dev != 0) {
          if (logical != NULL) {
            char label[40];
            UINTN n = 0;
            UINTN m = 0;

            while (n + 1u < sizeof(label) && dev->name[n] != '\0') {
              label[n] = dev->name[n];
              n++;
            }
            if (n + 3u < sizeof(label)) {
              label[n++] = ' ';
              label[n++] = '[';
              while (n + 2u < sizeof(label) && logical[m] != '\0') {
                label[n++] = logical[m++];
              }
              label[n++] = ']';
            }
            label[n] = '\0';
            copy_str(r.rec[k].name, sizeof(r.rec[k].name), label);
          } else {
            copy_str(r.rec[k].name, sizeof(r.rec[k].name), dev->name);
          }
          r.rec[k].kind = SYSINFO_KIND_DEV;
        }
      }
      break;
    case SYSINFO_DIR_PROC:
      copy_str(r.rec[k].name, sizeof(r.rec[k].name), g_proc[i].name);
      r.rec[k].kind = g_proc[i].kind;
      break;
    case SYSINFO_DIR_EXE:
      copy_str(r.rec[k].name, sizeof(r.rec[k].name), apps_win32_name(i));
      r.rec[k].size = apps_win32_size(i);
      r.rec[k].kind = SYSINFO_KIND_EXE;
      break;
    default:
      break;
    }
    r.h.n = (UINT8)(k + 1u);
  }
  answer(m, SYSINFO_RSP_FILES, &r, sizeof(r));
}

static void req_stats(const ipc_msg_t *m) {
  sysinfo_stats_t st;
  UINT32          i;
  UINT32          live = 0;

  memset(&st, 0, sizeof(st));
  st.uptime = sched_ticks();
  st.free_kb = pmm_free_count() * 4u;  /* pages are 4 KiB */
  /* Managed RAM = free + reserved. pmm_total_pages() counts up to the top
   * of the physical address space, which on a PC includes the PCI hole and
   * is not "memory"; free + reserved is exactly what the bitmap tracks. */
  st.total_kb = pmm_usable_pages() * 4u;
  for (i = 0; i < sched_task_count(); i++) {
    sched_info_t t;

    if (sched_task_info(i, &t) == 0 && t.state != 3u) {
      live++; /* state 3 = EXITED: still listed, but not alive */
    }
  }
  st.tasks = live;
  st.windows = nwm_window_count();
  {
    const ipc_stats_t *ip = ipc_stats();

    if (ip != 0) {
      st.ipc_sent = ip->delivered;
      st.ipc_drop = ip->dropped;
    }
  }
  st.accent = nwm_accent_get();
  st.wallpaper = nwm_wallpaper_get();
  answer(m, SYSINFO_RSP_STATS, &st, sizeof(st));
}

static void req_accent(const ipc_msg_t *m) {
  sysinfo_accent_t q;
  UINT32           rgb;

  if (m->hdr.len >= sizeof(q)) {
    memcpy(&q, m->payload, sizeof(q));
    if (q.set != 0u) {
      nwm_accent_set(q.rgb);
    }
  }
  rgb = nwm_accent_get();
  answer(m, SYSINFO_RSP_ACCENT, &rgb, sizeof(rgb));
}

/* Theme: one struct, two ids. The reply always carries both values so a
 * client can refresh its swatches without a second round trip. */
static void req_theme(const ipc_msg_t *m) {
  sysinfo_theme_t     q;
  sysinfo_theme_rsp_t r;

  if (m->hdr.len >= sizeof(q)) {
    memcpy(&q, m->payload, sizeof(q));
    if (q.id == 0u && q.value != 0u) {
      nwm_accent_set(q.value);
    } else if (q.id == 1u) {
      nwm_wallpaper_set(q.value);
    } else if (q.id == 2u) {
      nwm_theme_set_mode(q.value);
    }
  }
  memset(&r, 0, sizeof(r));
  r.accent = nwm_accent_get();
  r.wallpaper = nwm_wallpaper_get();
  r.mode = nwm_theme_mode();
  r.resolved = (UINT32)(nd_theme_is_dark() ? 1 : 0);
  r.version = nd_theme_version();
  answer(m, SYSINFO_RSP_THEME, &r, sizeof(r));
}

/* Dock: same one-struct/two-ids shape as the theme request. */
static void req_dock(const ipc_msg_t *m) {
  sysinfo_dock_t     q;
  sysinfo_dock_rsp_t r;
  const nd_dock_cfg_t *c;

  if (m->hdr.len >= sizeof(q)) {
    memcpy(&q, m->payload, sizeof(q));
    if (q.id == ND_DOCK_SET_RESET) {
      nd_dock_reset();
    } else if (q.id <= ND_DOCK_SET_SHOW_DOTS) {
      (void)nd_dock_set((UINT32)q.id, q.value);
    }
  }
  memset(&r, 0, sizeof(r));
  c = nd_dock_cfg();
  r.version = c->version;
  r.align = c->align;
  r.size = c->size;
  r.opacity = c->opacity;
  r.auto_hide = c->auto_hide;
  r.show_search = c->show_search;
  r.show_tray = c->show_tray;
  r.show_clock = c->show_clock;
  r.show_dots = c->show_dots;
  answer(m, SYSINFO_RSP_DOCK, &r, sizeof(r));
}

/* Global hotkeys: query, rebind (with conflict detection), reset, and the
 * capture flag that lets the settings page record a chord while the WM
 * forwards keys to it instead of firing the shortcut. */
static void req_hotkeys(const ipc_msg_t *m) {
  sysinfo_hotkey_req_t q;
  sysinfo_hotkey_rsp_t r;
  UINT32 status = (UINT32)ND_HOTKEY_OK;
  int    conflict = ND_HOTKEY_NO_CONFLICT;
  UINT32 i;

  memset(&q, 0, sizeof(q));
  if (m->hdr.len >= sizeof(q)) {
    memcpy(&q, m->payload, sizeof(q));
  }
  switch (q.op) {
  case SYSINFO_HOTKEY_OP_SET:
    status = (UINT32)nd_hotkey_set_binding((int)q.action, q.key,
                                           (UINT8)q.mods, (int)q.enabled);
    conflict = nd_hotkey_last_conflict();
    if (status == (UINT32)ND_HOTKEY_OK) {
      (void)hotkey_cfg_save();
    }
    break;
  case SYSINFO_HOTKEY_OP_RESET_ACTION:
    status = (UINT32)nd_hotkey_reset_action((int)q.action);
    conflict = nd_hotkey_last_conflict();
    if (status == (UINT32)ND_HOTKEY_OK) {
      (void)hotkey_cfg_save();
    }
    break;
  case SYSINFO_HOTKEY_OP_RESET_ALL:
    nd_hotkey_reset_all();
    (void)hotkey_cfg_save();
    break;
  case SYSINFO_HOTKEY_OP_CAPTURE:
    (void)nd_hotkey_set_capture((q.enabled != 0u) ? 1 : 0);
    break;
  case SYSINFO_HOTKEY_OP_QUERY:
  default:
    break;
  }
  memset(&r, 0, sizeof(r));
  r.status = status;
  r.conflict = (status == (UINT32)ND_HOTKEY_ECONFLICT && conflict >= 0)
                   ? (UINT32)conflict
                   : SYSINFO_HOTKEY_NO_CONFLICT;
  r.version = nd_hotkey_version();
  r.capture = (UINT32)nd_hotkey_capture();
  r.count = (UINT32)ND_HOTKEY_ACTION_COUNT;
  for (i = 0u; i < (UINT32)ND_HOTKEY_ACTION_COUNT &&
                i < SYSINFO_HOTKEY_SLOTS; i++) {
    const nd_hotkey_binding_t *b = nd_hotkey_binding((int)i);

    if (b != 0) {
      r.key[i] = b->key;
      r.mods[i] = b->mods;
      r.enabled[i] = b->enabled;
    }
  }
  answer(m, SYSINFO_RSP_HOTKEYS, &r, sizeof(r));
}

/* Notification center: post a message, page history, or manage per-app
 * permissions. The response is exactly one IPC payload (128 bytes): the
 * header carries counters and `data` holds either one history record
 * (116 bytes) or two permission records (2 * 56 bytes). */
static void notify_rsp_sync(sysinfo_notify_rsp_t *r) {
  r->version = nd_notify_version();
  r->unread = nd_notify_unread();
  r->total = (UINT8)nd_notify_history_count();
}

static void req_notify(const ipc_msg_t *m) {
  sysinfo_notify_req_t q;
  sysinfo_notify_rsp_t r;
  UINT32 i;

  if (m->hdr.len < sizeof(q)) {
    rsp_err(m);
    return;
  }
  memcpy(&q, m->payload, sizeof(q));
  memset(&r, 0, sizeof(r));
  r.kind = SYSINFO_NOTIFY_KIND_STATUS;

  switch (q.op) {
  case SYSINFO_NOTIFY_OP_POST:
    /* The IPC payload is untrusted: a full 40-byte title or 60-byte body
     * need not be NUL-terminated, so force terminators inside the copy
     * before handing the strings to the core. */
    q.title[sizeof(q.title) - 1u] = '\0';
    q.body[sizeof(q.body) - 1u] = '\0';
    r.status = nd_notify_post(q.app, q.title, q.body, q.time_hm,
                              (UINT32)sched_ticks());
    break;
  case SYSINFO_NOTIFY_OP_HISTORY: {
    const nd_notify_t *n = nd_notify_history_get(q.index);

    r.kind = SYSINFO_NOTIFY_KIND_HIST;
    if (n != 0) {
      sysinfo_notify_rec_t rec;

      memset(&rec, 0, sizeof(rec));
      rec.id = n->id;
      rec.app = n->app;
      rec.flags = n->read != 0u ? 1u : 0u;
      rec.time_hm = n->time_hm;
      copy_str(rec.title, sizeof(rec.title), n->title);
      copy_str(rec.body, sizeof(rec.body), n->body);
      _Static_assert(sizeof(rec) <= sizeof(r.data), "notify rec fits");
      memcpy(r.data, &rec, sizeof(rec));
      r.n = 1u;
    }
    break;
  }
  case SYSINFO_NOTIFY_OP_APPS:
    r.kind = SYSINFO_NOTIFY_KIND_APPS;
    r.total = (UINT8)nd_notify_app_count();
    for (i = 0u; i < 2u; i++) {
      UINT32 app = (UINT32)q.index + i;
      sysinfo_notify_perm_t p;

      if (app >= nd_notify_app_count()) {
        break;
      }
      memset(&p, 0, sizeof(p));
      p.app = (UINT8)app;
      p.mode = nd_notify_perm(app);
      p.unread = (UINT16)nd_notify_unread_for_app(app);
      copy_str(p.key, sizeof(p.key), nd_notify_app_key(app));
      copy_str(p.zh, sizeof(p.zh), nd_notify_app_zh(app));
      copy_str(p.en, sizeof(p.en), nd_notify_app_en(app));
      _Static_assert(sizeof(p) * 2u <= sizeof(r.data), "notify perms fit");
      memcpy(r.data + i * sizeof(p), &p, sizeof(p));
      r.n = (UINT8)(i + 1u);
    }
    break;
  case SYSINFO_NOTIFY_OP_SET_PERM: {
    int rc = notify_cfg_set_perm(q.app, q.mode);

    r.status = rc < 0 ? 1u : (rc > 0 ? 0u : 2u);
    break;
  }
  case SYSINFO_NOTIFY_OP_MARK_READ:
    r.status = nd_notify_mark_read(q.id) > 0 ? 0u : 1u;
    break;
  case SYSINFO_NOTIFY_OP_MARK_ALL:
    (void)nd_notify_mark_all_read();
    r.status = 0u;
    break;
  case SYSINFO_NOTIFY_OP_CLEAR:
    nd_notify_clear_history();
    r.status = 0u;
    break;
  case SYSINFO_NOTIFY_OP_RESET_PERMS:
    (void)notify_cfg_reset_perms();
    r.status = 0u;
    break;
  case SYSINFO_NOTIFY_OP_STATUS:
  default:
    if (q.op != SYSINFO_NOTIFY_OP_STATUS) {
      r.status = 1u;
    }
    break;
  }
  notify_rsp_sync(&r);
  answer(m, SYSINFO_RSP_NOTIFY, &r, sizeof(r));
}

/* Kill: the reply says what happened, the client shows it. */
static void req_kill(const ipc_msg_t *m) {
  sysinfo_kill_t q;
  INT32          rc;

  if (m->hdr.len < sizeof(q)) {
    rsp_err(m);
    return;
  }
  memcpy(&q, m->payload, sizeof(q));
  rc = sched_kill(q.pid);
  answer(m, SYSINFO_RSP_OK, &rc, sizeof(rc));
}

/* ---- network ---------------------------------------------------------- */

static void req_net(const ipc_msg_t *m) {
  sysinfo_net_t n;
  netdev_t     *d = net_active();
  const net_cfg_t *c = net_cfg();
  UINT32 i;

  for (i = 0; i < sizeof(n); i++) {
    ((UINT8 *)&n)[i] = 0;
  }
  n.ndev = (UINT8)net_count();
  n.dhcp = net_dhcp_state();
  n.ping_state = (UINT8)net_ping_status();
  n.tcp_state = (UINT8)net_tcp_status();
  n.ip = c->ip;
  n.mask = c->mask;
  n.gw = c->gw;
  n.rtt_ms = net_ping_rtt_ms();
  n.tcp_bytes = net_tcp_bytes();
  n.ncsi = (UINT8)net_ncsi_status();
  n.http_code = net_ncsi_http_code();
  n.ncsi_ms = net_ncsi_elapsed_ms();
  if (d != 0) {
    n.link = d->link;
    n.state = d->state;
    n.speed_mbps = (UINT16)d->speed_mbps;
    copy_str(n.model, sizeof(n.model), d->model);
    n.rx_pkts = d->rx_pkts;
    n.tx_pkts = d->tx_pkts;
    n.rx_err = d->rx_err;
    n.tx_err = d->tx_err;
    for (i = 0; i < 6u; i++) {
      n.mac[i] = d->mac[i];
    }
  }
  answer(m, SYSINFO_RSP_NET, &n, sizeof(n));
}

static void req_netdevs(const ipc_msg_t *m) {
  sysinfo_netdevs_t out;
  sysinfo_list_req_t q;
  UINT32 i;

  if (m->hdr.len < sizeof(q)) {
    rsp_err(m);
    return;
  }
  memcpy(&q, m->payload, sizeof(q));
  for (i = 0; i < sizeof(out); i++) {
    ((UINT8 *)&out)[i] = 0;
  }
  out.n = 0;
  for (i = 0; i < 2u; i++) {
    netdev_t *d = net_dev((int)(q.index + i));

    if (d == 0) {
      break;
    }
    copy_str(out.dev[i].name, sizeof(out.dev[i].name), d->name);
    out.dev[i].link = d->link;
    out.dev[i].state = d->state;
    {
      UINT32 k;

      for (k = 0; k < 6u; k++) {
        out.dev[i].mac[k] = d->mac[k];
      }
    }
    out.n++;
  }
  answer(m, SYSINFO_RSP_NET, &out, sizeof(out));
}

static void req_ping(const ipc_msg_t *m) {
  UINT32 ip = 0;
  INT32  rc;

  if (m->hdr.len >= 4u) {
    memcpy(&ip, m->payload, 4);
  }
  rc = (INT32)net_ping(ip);
  answer(m, SYSINFO_RSP_OK, &rc, sizeof(rc));
}

static void req_tcp_test(const ipc_msg_t *m) {
  UINT32 ip = 0;
  UINT16 port = 0;
  INT32  rc;

  if (m->hdr.len >= 6u) {
    memcpy(&ip, m->payload, 4);
    memcpy(&port, m->payload + 4, 2);
  }
  rc = (INT32)net_tcp_test(ip, port);
  answer(m, SYSINFO_RSP_OK, &rc, sizeof(rc));
}

/* Starts the probe; the verdict shows up in the next SYSINFO_REQ_NET. */
static void req_ncsi(const ipc_msg_t *m) {
  INT32 rc = (INT32)net_ncsi_check();

  answer(m, SYSINFO_RSP_OK, &rc, sizeof(rc));
}

/* ---- task manager: rich records and actions --------------------------- */

/* The client reads this reply as `u16 total, u8 n, u8 pad, Task2 rec[3]`
 * (apps/src/sinfo.rs Tasks2Rsp), so the first record has to start at byte 4.
 * The kernel side once carried an extra 4-byte pad word here; the sender then
 * wrote records at byte 8 while the reader kept taking them from byte 4, which
 * shifted every field by one: the name column came out empty (it began in the
 * zeroed tail of the previous field) and every process's state read as 0 and
 * printed "idle". These two asserts fail the build if either half drifts. */
_Static_assert(__builtin_offsetof(sysinfo_tasks2_t, rec) == 4u,
               "tasks2 records must start at byte 4 (Tasks2Rsp layout)");
_Static_assert(sizeof(sysinfo_tasks2_t) == 4u + 3u * 40u,
               "tasks2 reply must be a 4-byte header plus three 40-byte records");

static void req_tasks2(const ipc_msg_t *m) {
  sysinfo_list_req_t q;
  sysinfo_tasks2_t   r;
  UINT32             i;
  UINT32             live = 0;
  UINT32             seen = 0;
  UINT32             out = 0;

  if (m->hdr.len < sizeof(q)) {
    rsp_err(m);
    return;
  }
  memcpy(&q, m->payload, sizeof(q));
  if (q.max == 0u || q.max > SYSINFO_RECS) {
    q.max = SYSINFO_RECS;
  }
  for (i = 0; i < sizeof(r); i++) {
    ((UINT8 *)&r)[i] = 0;
  }
  for (i = 0; i < SCHED_MAX_TASKS; i++) {
    sched_info2_t t;

    if (sched_task_info2(i, &t) == 0 && t.state != 3u) {
      live++;
    }
  }
  r.total = (UINT16)live;
  for (i = 0; i < SCHED_MAX_TASKS && out < q.max; i++) {
    sched_info2_t t;

    if (sched_task_info2(i, &t) != 0) {
      continue;
    }
    if (t.state == 3u) {
      continue; /* EXITED: not shown in the task manager */
    }
    if (seen++ < q.index) {
      continue;
    }
    memcpy(r.rec + out * sizeof(sched_info2_t), &t, sizeof(t));
    out++;
  }
  r.n = (UINT8)out;
  answer(m, SYSINFO_RSP_TASKS2, &r, sizeof(r));
}

static void req_task_action(const ipc_msg_t *m) {
  sysinfo_tact_t a;
  INT32          rc;

  if (m->hdr.len < sizeof(a)) {
    rsp_err(m);
    return;
  }
  memcpy(&a, m->payload, sizeof(a));
  switch (a.action) {
  case 0:
    rc = (INT32)sched_kill(a.pid);
    break;
  case 1:
    rc = (INT32)sched_suspend(a.pid);
    break;
  case 2:
    rc = (INT32)sched_resume(a.pid);
    break;
  default:
    rc = -1;
    break;
  }
  answer(m, SYSINFO_RSP_OK, &rc, sizeof(rc));
}

static void req_spawn(const ipc_msg_t *m) {
  UINT8 which = 0xFFu;
  INT32 rc;

  if (m->hdr.len >= 1u) {
    which = m->payload[0];
  }
  /* This service runs from the timer tick, so the task that will be built
   * cannot read its parent from the current task: name the requester
   * explicitly and clear it again however the launch ends. */
  sched_set_launch_parent(m->hdr.sender);
  rc = apps_launch(which);
  sched_set_launch_parent(0u);
  if (rc == 0 || rc == APPS_ERUNNING) {
    /* The result travels back so the caller can say "already running"
     * instead of pretending it started a second copy. */
    answer(m, SYSINFO_RSP_OK, &rc, sizeof(rc));
  } else {
    rsp_err(m);
  }
}

/* Language: one switch, persisted on a persistent root. Live boots answer
 * with the in-memory value and ignore the write. */
static void req_lang(const ipc_msg_t *m) {
  sysinfo_lang_t     q;
  sysinfo_lang_rsp_t r;

  if (m->hdr.len >= sizeof(q)) {
    memcpy(&q, m->payload, sizeof(q));
    if (q.set != 0u && q.value <= ND_LANG_EN) {
      nd_lang_set(q.value);
      lang_save(q.value);
    }
  }
  r.lang = nd_lang_get();
  r.version = nd_lang_version();
  answer(m, SYSINFO_RSP_OK, &r, sizeof(r));
}

/* Terms of Use: query acceptance or record it for the current version. */
static void req_terms(const ipc_msg_t *m) {
  sysinfo_terms_t     q;
  sysinfo_terms_rsp_t r;
  UINT32 i;

  memset(&q, 0, sizeof(q));
  if (m->hdr.len >= sizeof(q)) {
    memcpy(&q, m->payload, sizeof(q));
  }
  if (q.set != 0u) {
    terms_accept();
  }
  memset(&r, 0, sizeof(r));
  r.accepted = (UINT32)(terms_accepted() ? 1u : 0u);
  r.count = NOVUS_COMPONENT_COUNT;
  for (i = 0; i + 1u < sizeof(r.version) &&
              NOVUS_COMPONENT_TERMS_VERSION[i] != '\0'; i++) {
    r.version[i] = NOVUS_COMPONENT_TERMS_VERSION[i];
  }
  answer(m, SYSINFO_RSP_TERMS, &r, sizeof(r));
}

/* One component's version and custom content from the generated table. */
static void req_component(const ipc_msg_t *m) {
  sysinfo_component_t     q;
  sysinfo_component_rsp_t r;
  const novus_component_t *c;
  UINT32 i;

  if (m->hdr.len < sizeof(q)) {
    rsp_err(m);
    return;
  }
  memcpy(&q, m->payload, sizeof(q));
  if (q.index >= NOVUS_COMPONENT_COUNT) {
    rsp_err(m);
    return;
  }
  c = &g_novus_components[q.index];
  memset(&r, 0, sizeof(r));
  r.count = NOVUS_COMPONENT_COUNT;
  r.enabled = c->enabled;
  for (i = 0; i + 1u < sizeof(r.id) && c->id[i] != '\0'; i++) r.id[i] = c->id[i];
  for (i = 0; i + 1u < sizeof(r.kind) && c->kind[i] != '\0'; i++) r.kind[i] = c->kind[i];
  for (i = 0; i + 1u < sizeof(r.version) && c->version[i] != '\0'; i++) r.version[i] = c->version[i];
  for (i = 0; i + 1u < sizeof(r.custom) && c->custom[i] != '\0'; i++) r.custom[i] = c->custom[i];
  answer(m, SYSINFO_RSP_COMPONENT, &r, sizeof(r));
}

/* The graphics outputs: how many displays the firmware offered, how big
 * they are, and whether the link is digital or analog. */
static void req_display(const ipc_msg_t *m) {
  sysinfo_display_rsp_t r;
  const nd_output_t  *outs;
  UINT32             count = 0;
  UINT32             i;

  outs = nd_outputs(&count);
  memset(&r, 0, sizeof(r));
  if (count > SYSINFO_DISPLAY_MAX) {
    count = SYSINFO_DISPLAY_MAX;
  }
  for (i = 0; i < count; i++) {
    r.out[i].width = outs[i].width;
    r.out[i].height = outs[i].height;
    r.out[i].pref_width = outs[i].pref_width;
    r.out[i].pref_height = outs[i].pref_height;
    r.out[i].flags = (outs[i].digital != 0u ? 1u : 0u) |
                     (outs[i].primary != 0u ? 2u : 0u);
  }
  r.count = count;
  /* The controller behind the outputs, as gpu.c identified it. */
  {
    const char *g = gpu_summary();
    UINT32      i = 0u;

    while (g[i] != '\0' && i + 1u < sizeof(r.gpu)) {
      r.gpu[i] = g[i];
      i++;
    }
    r.gpu[i] = '\0';
  }
  answer(m, SYSINFO_RSP_DISPLAY, &r, sizeof(r));
}

/* ---- multi-monitor configuration ------------------------------------- */
static void fill_display_cfg(sysinfo_display_cfg_rsp_t *r) {
  UINT32 i;
  UINT32 n;
  UINT32 dw = 0u, dh = 0u;

  memset(r, 0, sizeof(*r));
  n = nd_mm_count();
  if (n == 0u) {
    r->status = 2u; /* no display stack on this build/machine */
    return;
  }
  r->status = 0u;
  r->topology = nd_mm_topology();
  if (nd_mm_canvas_size(&dw, &dh) == 0) {
    r->desktop_width = dw;
    r->desktop_height = dh;
  }
  if (n > SYSINFO_DISPLAY_MAX) {
    n = SYSINFO_DISPLAY_MAX;
  }
  r->count = n;
  for (i = 0u; i < n; i++) {
    const nd_mm_output_t *o = nd_mm_output(i);
    sysinfo_display_cfg_out_t *d = &r->out[i];
    UINT16 flags = 0u;

    if (o == 0) {
      continue;
    }
    d->width = o->width;
    d->height = o->height;
    d->refresh_mhz = o->refresh_mhz;
    d->mode_count = o->mode_count;
    d->x = (INT16)o->x;
    d->y = (INT16)o->y;
    if (o->digital) flags |= SYSINFO_DISPLAY_FLAG_DIGITAL;
    if (o->primary) flags |= SYSINFO_DISPLAY_FLAG_PRIMARY;
    if (o->enabled) flags |= SYSINFO_DISPLAY_FLAG_ENABLED;
    if (o->present) flags |= SYSINFO_DISPLAY_FLAG_AVAILABLE;
    d->flags = flags;
  }
}

static void req_display_cfg(const ipc_msg_t *m) {
#if CONFIG_NOVUS_DISPLAY
  sysinfo_display_cfg_req_t req;
  sysinfo_display_cfg_rsp_t r;
  int rc = 0;

  memset(&req, 0, sizeof(req));
  if (m->hdr.len >= sizeof(req)) {
    memcpy(&req, m->payload, sizeof(req));
  } else if (m->hdr.len >= sizeof(UINT32)) {
    memcpy(&req, m->payload, m->hdr.len < sizeof(req) ? m->hdr.len : sizeof(req));
  }
  /* Query only needs to look at live state; every other op goes through the
   * display HAL, which validates and applies the new topology immediately. */
  switch (req.op) {
  case SYSINFO_DCFG_QUERY:
    rc = 0;
    break;
  case SYSINFO_DCFG_SET_TOPOLOGY:
    rc = nd_display_set_topology(req.a == ND_MM_MODE_EXTEND ? ND_MM_MODE_EXTEND
                                                            : ND_MM_MODE_CLONE);
    break;
  case SYSINFO_DCFG_ENABLE:
    rc = nd_display_enable_output(req.index, req.a != 0u);
    break;
  case SYSINFO_DCFG_SET_PRIMARY:
    rc = nd_display_set_primary(req.index);
    break;
  case SYSINFO_DCFG_SET_RESOLUTION:
    rc = nd_display_set_resolution(req.index, req.a, req.b, req.c);
    break;
  case SYSINFO_DCFG_SET_POSITION:
    rc = nd_display_set_position(req.index, (INT32)req.a, (INT32)req.b);
    break;
  case SYSINFO_DCFG_PLACE:
    rc = nd_display_place_output(req.index, req.a);
    break;
  case SYSINFO_DCFG_AUTO_LAYOUT:
    rc = nd_display_auto_layout();
    break;
  case SYSINFO_DCFG_RESET:
    rc = nd_display_reset_topology();
    break;
  default:
    fill_display_cfg(&r);
    r.status = (r.status == 0u) ? 1u : r.status;
    answer(m, SYSINFO_RSP_DISPLAY_CFG, &r, sizeof(r));
    return;
  }
  fill_display_cfg(&r);
  if (r.status == 0u && rc != 0) {
    r.status = 1u;
  }
  answer(m, SYSINFO_RSP_DISPLAY_CFG, &r, sizeof(r));
#else
  sysinfo_display_cfg_rsp_t r;
  memset(&r, 0, sizeof(r));
  r.status = 2u;
  answer(m, SYSINFO_RSP_DISPLAY_CFG, &r, sizeof(r));
#endif
}

static void req_display_modes(const ipc_msg_t *m) {
  sysinfo_display_modes_rsp_t r;
  sysinfo_display_modes_req_t req;
  UINT32 i;

  memset(&r, 0, sizeof(r));
  memset(&req, 0, sizeof(req));
  if (m->hdr.len >= sizeof(req)) {
    memcpy(&req, m->payload, sizeof(req));
  }
  r.status = 2u;
  r.index = req.index;
#if CONFIG_NOVUS_DISPLAY
  {
    const nd_mm_output_t *o = nd_mm_output(req.index);

    if (o != 0) {
      r.status = 0u;
      r.total = o->mode_count;
      r.selected_width = o->width;
      r.selected_height = o->height;
      r.selected_refresh_mhz = o->refresh_mhz;
      for (i = 0u; i < SYSINFO_DISPLAY_MODE_PAGE; i++) {
        UINT32 k = req.offset + i;
        if (k >= o->mode_count) {
          break;
        }
        r.modes[i].width = o->modes[k].width;
        r.modes[i].height = o->modes[k].height;
        r.modes[i].refresh_mhz = o->modes[k].refresh_mhz;
      }
    }
  }
#endif
  answer(m, SYSINFO_RSP_DISPLAY_MODES, &r, sizeof(r));
}

/* Name-based launch: the wire format is the task name, zero padded. Kept
 * alongside the M8 index request so adding an app cannot change what an
 * old caller meant. */
static void req_spawn_name(const ipc_msg_t *m) {
  char  name[16];
  UINT32 i;
  INT32 rc;

  if (m->hdr.len == 0u) {
    rsp_err(m);
    return;
  }
  memset(name, 0, sizeof(name));
  for (i = 0; i + 1u < sizeof(name) && i < m->hdr.len; i++) {
    name[i] = (char)m->payload[i];
  }
  sched_set_launch_parent(m->hdr.sender);
  rc = apps_launch_name(name);
  sched_set_launch_parent(0u);
  /* "Already running" is not a failure, it is the normal second click. The
   * dock has always turned it into "bring the window forward" (the deferred
   * launch path in apps.c), but this request - the one settings' 可启动 row,
   * the shell's `run` and every "open with" use - only answered -100 and
   * stopped there. Asking to start an app that was already up therefore did
   * nothing at all, which reads as a dead button; the window stayed buried
   * behind whatever covered it. Raise and focus the existing window here so
   * every launcher behaves like the dock. */
  if (rc == APPS_ERUNNING) {
    task_t *t = sched_find_name(name);

    if (t != 0) {
      kputs("[SYS] spawn name: already running, raised: ");
      kputs(name);
      kputs("\n");
      (void)nwm_activate_owner(t->pid);
    }
  }
  if (rc == 0 || rc == APPS_ERUNNING) {
    answer(m, SYSINFO_RSP_OK, &rc, sizeof(rc));
  } else {
    rsp_err(m);
  }
}

/* The settings app asks before it draws the installer entry, so a machine
 * booted from an installed disk never offers a button that can only fail. */
static void req_install(const ipc_msg_t *m) {
  UINT32 available = install_available() ? 1u : 0u;

  answer(m, SYSINFO_RSP_INSTALL, &available, sizeof(available));
}

/* ---- device manager --------------------------------------------------- */

/* The whole tree, three nodes per reply. Paging starts at index 0, which is
 * also where the table is rebuilt: the dynamic parts (block devices, USB,
 * network, outputs) cost a table walk, and a rebuild between two pages
 * cannot reorder the PCI nodes the previous page came from. */
static void req_devlist(const ipc_msg_t *m) {
  sysinfo_list_req_t q;
  sysinfo_devs_rsp_t r;
  UINT32             i;
  UINT32             out = 0;
  UINT32             total;

  if (m->hdr.len < sizeof(q)) {
    rsp_err(m);
    return;
  }
  memcpy(&q, m->payload, sizeof(q));
  if (q.max == 0u || q.max > SYSINFO_DEV_RECS) {
    q.max = SYSINFO_DEV_RECS;
  }
  memset(&r, 0, sizeof(r));
  if (q.index == 0u) {
    devtab_refresh();
  }
  total = (UINT32)devtab_count();
  r.h.total = (UINT16)total;
  for (i = q.index; i < total && out < q.max; i++) {
    const devnode_t *d = devtab_at((int)i);

    if (d == 0) {
      break;
    }
    r.rec[out].parent = d->parent;
    r.rec[out].class_id = d->class;
    r.rec[out].status = d->status;
    r.rec[out].kind = d->kind;
    r.rec[out].idx = d->idx;
    r.rec[out].flags = d->flags;
    copy_str(r.rec[out].name, sizeof(r.rec[out].name), d->name);
    out++;
  }
  r.h.n = (UINT8)out;
  answer(m, SYSINFO_RSP_DEVLIST, &r, sizeof(r));
}

/* One page of a property tab. `h.total` is the tab's field count, so the
 * client stops when its index reaches it. */
static void req_devfield(const ipc_msg_t *m) {
  sysinfo_devfield_req_t q;
  sysinfo_devfields_rsp_t r;
  int                    total;
  UINT32                 i;

  if (m->hdr.len < sizeof(q)) {
    rsp_err(m);
    return;
  }
  memcpy(&q, m->payload, sizeof(q));
  memset(&r, 0, sizeof(r));
  total = devtab_field_count((int)q.dev, q.tab);
  if (total < 0) {
    total = 0;
  }
  r.h.total = (UINT16)total;
  for (i = 0; i < SYSINFO_DEVF_RECS; i++) {
    devfield_t f;
    UINT32     index = (UINT32)q.index + i;

    if (index >= (UINT32)total) {
      break;
    }
    if (devtab_field_at((int)q.dev, q.tab, (int)index, &f) == 0) {
      break;
    }
    r.rec[i].key = f.key;
    r.rec[i].group = f.group;
    copy_str(r.rec[i].value, sizeof(r.rec[i].value), f.value);
    r.h.n = (UINT8)(i + 1u);
  }
  answer(m, SYSINFO_RSP_DEVFIELD, &r, sizeof(r));
}

/* Low-level tuning: apply one scheduler setting and return the snapshot. */
static void req_tune(const ipc_msg_t *m) {
  sysinfo_tune_t     q;
  sysinfo_tune_rsp_t r;
  UINT64             pid;
  UINT32             prio = 0, slice = 0, eff = 0, disp = 0, ticks = 0;
  int                rc;

  if (m->hdr.len < sizeof(q)) {
    rsp_err(m);
    return;
  }
  memcpy(&q, m->payload, sizeof(q));
  pid = (q.id == TUNE_ID_MODE) ? 0u : (q.pid != 0u ? q.pid : m->hdr.sender);
  if (q.set != 0u) {
    rc = sched_tune_apply(pid, q.id, q.value);
    if (rc < 0) {
      rsp_err(m);
      return;
    }
  }
  memset(&r, 0, sizeof(r));
  r.pid = pid;
  r.supported = TUNE_SUPPORTED_MASK;
  r.mode = sched_perf_mode();
  r.base_slice = sched_base_slice();
  if (q.id != TUNE_ID_MODE) {
    if (sched_tune_info(pid, &prio, &slice, &eff, &disp, &ticks) != 0) {
      rsp_err(m);
      return;
    }
    r.prio = (UINT8)prio;
    r.slice = slice;
    r.effective = eff;
    r.dispatches = disp;
    r.ticks = ticks;
  }
  answer(m, SYSINFO_RSP_TUNE, &r, sizeof(r));
}

static void req_monitor(const ipc_msg_t *m) {
  sysinfo_monitor_t r;
  UINT64 core[SYSINFO_MONITOR_CPUS];
  shared_mem_t *sm;
  netdev_t *d;
  UINT32 i;

  _Static_assert(sizeof(sysinfo_monitor_t) <= 128u,
                 "sysinfo_monitor_t must fit one IPC payload");
  memset(&r, 0, sizeof(r));
  for (i = 0; i < SYSINFO_MONITOR_CPUS; i++) {
    core[i] = 0u;
  }
  r.uptime = sched_ticks();
  sched_monitor_cpu(&r.cpu_total_ticks, &r.cpu_busy_ticks, core,
                    SYSINFO_MONITOR_CPUS);
  for (i = 0; i < SYSINFO_MONITOR_CPUS; i++) {
    r.core_busy[i] = core[i];
  }
  r.mem_total_kb = (UINT64)pmm_usable_pages() * 4u;
  r.mem_free_kb = (UINT64)pmm_free_count() * 4u;
  blkdev_io_stats(&r.disk_read_bytes, &r.disk_write_bytes);
  net_io_stats(&r.net_rx_bytes, &r.net_tx_bytes);
  sm = shared_mem_get();
  r.cpu_count = (sm != NULL && sm->cpu_cores != 0u) ? sm->cpu_cores : 1u;
  d = net_active();
  if (d != NULL) {
    r.net_speed_mbps = d->speed_mbps;
    r.net_link = d->link;
    r.net_state = d->state;
  }
  answer(m, SYSINFO_RSP_MONITOR, &r, sizeof(r));
}

/* ---- firewall panel --------------------------------------------------- */

static void fw_name_out(char dst[24], const char *src) {
  UINT32 i = 0u;
  while (i < 23u && src[i] != '\0') {
    dst[i] = src[i];
    i++;
  }
  while (i < 24u) dst[i++] = '\0';
}

static void fw_fill_snapshot(sysinfo_firewall_rsp_t *r) {
  fw_status_t st;
  memset(&st, 0, sizeof(st));
  net_firewall_get_status(&st);
  r->enabled = st.enabled;
  r->block_all_inbound = st.block_all_inbound;
  r->block_all_outbound = st.block_all_outbound;
  r->block_icmp = st.block_icmp;
  r->rule_count = st.rule_count;
  r->listen_count = net_firewall_listen_count();
  r->passed = st.passed;
  r->blocked = st.blocked;
  r->blocked_in = st.blocked_in;
  r->blocked_out = st.blocked_out;
}

static void fw_fill_rule(sysinfo_firewall_rsp_t *r, UINT32 index) {
  fw_rule_t rl;
  memset(&rl, 0, sizeof(rl));
  if (net_firewall_get_rule(index, &rl) != NET_FW_OK) return;
  r->rule_index = index;
  r->rule_enabled = rl.enabled;
  r->rule_direction = rl.direction;
  r->rule_proto = rl.proto;
  r->rule_action = rl.action;
  r->rule_port = rl.port;
  fw_name_out(r->rule_name, rl.name);
}

static int fw_req_rule_valid(const sysinfo_firewall_req_t *q) {
  if (q->direction > 1u || q->action > 1u || q->rule_enabled > 1u) return 0;
  if (q->proto != NET_FW_PROTO_ANY && q->proto != NET_FW_PROTO_ICMP &&
      q->proto != NET_FW_PROTO_TCP && q->proto != NET_FW_PROTO_UDP) {
    return 0;
  }
  if (q->port > 65535u) return 0;
  if (q->proto != NET_FW_PROTO_TCP && q->proto != NET_FW_PROTO_UDP &&
      q->port != 0u) {
    return 0;
  }
  return 1;
}

static void fw_prepare_rule(const sysinfo_firewall_req_t *q, fw_rule_t *r) {
  memset(r, 0, sizeof(*r));
  r->enabled = (UINT8)q->rule_enabled;
  r->direction = (UINT8)q->direction;
  r->proto = (UINT8)q->proto;
  r->action = (UINT8)q->action;
  r->port = (UINT16)q->port;
  memcpy(r->name, q->name, sizeof(r->name));
  r->name[NET_FW_RULE_NAME - 1u] = '\0';
}

static UINT32 fw_map_rc(int rc) {
  if (rc == NET_FW_OK) return SYSINFO_FW_STATUS_OK;
  if (rc == NET_FW_EFULL) return SYSINFO_FW_STATUS_FULL;
  if (rc == NET_FW_ENOTFOUND) return SYSINFO_FW_STATUS_NOTFOUND;
  return SYSINFO_FW_STATUS_INVALID;
}

static void req_firewall(const ipc_msg_t *m) {
  sysinfo_firewall_req_t q;
  sysinfo_firewall_rsp_t r;
  fw_rule_t rl;
  fw_listen_t l;
  UINT32 idx = 0u;
  int rc;

  if (m->hdr.len < sizeof(q)) {
    rsp_err(m);
    return;
  }
  memset(&q, 0, sizeof(q));
  memcpy(&q, m->payload, sizeof(q));
  memset(&r, 0, sizeof(r));
  fw_fill_snapshot(&r);

  switch (q.op) {
  case SYSINFO_FW_OP_QUERY:
    r.status = SYSINFO_FW_STATUS_OK;
    break;
  case SYSINFO_FW_OP_SET_CONFIG:
    if (q.enabled > 1u || q.block_all_inbound > 1u ||
        q.block_all_outbound > 1u || q.block_icmp > 1u) {
      r.status = SYSINFO_FW_STATUS_INVALID;
      break;
    }
    rc = net_firewall_set_config((UINT8)q.enabled,
                                 (UINT8)q.block_all_inbound,
                                 (UINT8)q.block_all_outbound,
                                 (UINT8)q.block_icmp);
    r.status = fw_map_rc(rc);
    fw_fill_snapshot(&r);
    break;
  case SYSINFO_FW_OP_GET_RULE:
    if (net_firewall_get_rule(q.index, &rl) == NET_FW_OK) {
      r.status = SYSINFO_FW_STATUS_OK;
      fw_fill_rule(&r, q.index);
    } else {
      r.status = SYSINFO_FW_STATUS_NOTFOUND;
    }
    break;
  case SYSINFO_FW_OP_ADD_RULE:
    if (!fw_req_rule_valid(&q)) {
      r.status = SYSINFO_FW_STATUS_INVALID;
      break;
    }
    fw_prepare_rule(&q, &rl);
    rc = net_firewall_add_rule(&rl, &idx);
    r.status = fw_map_rc(rc);
    if (rc == NET_FW_OK) fw_fill_rule(&r, idx);
    fw_fill_snapshot(&r);
    break;
  case SYSINFO_FW_OP_SET_RULE:
    if (!fw_req_rule_valid(&q)) {
      r.status = SYSINFO_FW_STATUS_INVALID;
      break;
    }
    fw_prepare_rule(&q, &rl);
    rc = net_firewall_set_rule(q.index, &rl);
    r.status = fw_map_rc(rc);
    if (rc == NET_FW_OK) fw_fill_rule(&r, q.index);
    break;
  case SYSINFO_FW_OP_DEL_RULE:
    rc = net_firewall_del_rule(q.index);
    r.status = fw_map_rc(rc);
    if (rc == NET_FW_OK) r.rule_index = q.index;
    fw_fill_snapshot(&r);
    break;
  case SYSINFO_FW_OP_TOGGLE_RULE:
    rc = net_firewall_toggle_rule(q.index);
    r.status = fw_map_rc(rc);
    if (rc == NET_FW_OK) fw_fill_rule(&r, q.index);
    break;
  case SYSINFO_FW_OP_CLEAR_RULES:
    rc = net_firewall_clear_rules();
    r.status = fw_map_rc(rc);
    fw_fill_snapshot(&r);
    break;
  case SYSINFO_FW_OP_RESET:
    net_firewall_reset_defaults();
    r.status = SYSINFO_FW_STATUS_OK;
    fw_fill_snapshot(&r);
    break;
  case SYSINFO_FW_OP_LISTEN:
    memset(&l, 0, sizeof(l));
    rc = net_firewall_listen_get(q.index, &l);
    if (rc == NET_FW_OK) {
      r.status = SYSINFO_FW_STATUS_OK;
      r.listen_proto = l.proto;
      r.listen_port = l.port;
      r.listen_blocked = l.blocked;
      fw_name_out(r.listen_name, l.name);
    } else {
      r.status = SYSINFO_FW_STATUS_NOTFOUND;
    }
    break;
  default:
    r.status = SYSINFO_FW_STATUS_BADOP;
    break;
  }
  answer(m, SYSINFO_RSP_FIREWALL, &r, sizeof(r));
}

static void handle(const ipc_msg_t *m) {
  switch (m->hdr.type) {
  case SYSINFO_REQ_TASKS:
    req_tasks(m);
    break;
  case SYSINFO_REQ_FILES:
    req_files(m);
    break;
  case SYSINFO_REQ_STATS:
    req_stats(m);
    break;
  case SYSINFO_REQ_ACCENT:
    req_accent(m);
    break;
  case SYSINFO_REQ_NET:
    req_net(m);
    break;
  case SYSINFO_REQ_NETDEVS:
    req_netdevs(m);
    break;
  case SYSINFO_REQ_PING:
    req_ping(m);
    break;
  case SYSINFO_REQ_TCP:
    req_tcp_test(m);
    break;
  case SYSINFO_REQ_NCSI:
    req_ncsi(m);
    break;
  case SYSINFO_REQ_TASKS2:
    req_tasks2(m);
    break;
  case SYSINFO_REQ_TACT:
    req_task_action(m);
    break;
  case SYSINFO_REQ_SPAWN:
    req_spawn(m);
    break;
  case SYSINFO_REQ_SPAWN_NAME:
    req_spawn_name(m);
    break;
  case SYSINFO_REQ_INSTALL:
    req_install(m);
    break;
  case SYSINFO_REQ_LANG:
    req_lang(m);
    break;
  case SYSINFO_REQ_TERMS:
    req_terms(m);
    break;
  case SYSINFO_REQ_COMPONENT:
    req_component(m);
    break;
  case SYSINFO_REQ_DISPLAY:
    req_display(m);
    break;
  case SYSINFO_REQ_DISPLAY_CFG:
    req_display_cfg(m);
    break;
  case SYSINFO_REQ_DISPLAY_MODES:
    req_display_modes(m);
    break;
  case SYSINFO_REQ_DEVLIST:
    req_devlist(m);
    break;
  case SYSINFO_REQ_DEVFIELD:
    req_devfield(m);
    break;
  case SYSINFO_REQ_THEME:
    req_theme(m);
    break;
  case SYSINFO_REQ_DOCK:
    req_dock(m);
    break;
  case SYSINFO_REQ_HOTKEYS:
    req_hotkeys(m);
    break;
  case SYSINFO_REQ_NOTIFY:
    req_notify(m);
    break;
  case SYSINFO_REQ_FIREWALL:
    req_firewall(m);
    break;
  case SYSINFO_REQ_KILL:
    req_kill(m);
    break;
  case SYSINFO_REQ_TUNE:
    req_tune(m);
    break;
  case SYSINFO_REQ_MONITOR:
    req_monitor(m);
    break;
  default:
    rsp_err(m);
    break;
  }
}

/* ---- service ---------------------------------------------------------- */

void sysinfo_init(void) {
  if (ipc_port_create(SYSINFO_PORT_NAME, 0, 0, &g_port) != IPC_OK) {
    kputs("[SYS] ERROR: no port for the sysinfo service\n");
    return;
  }
  kputs("[SYS] sysinfo up: files, tasks, stats on port ");
  kputs_hex(g_port);
  kputs("\n");
}

void sysinfo_tick(void) {
  ipc_msg_t msg;
  UINT32    n = 0;

  if (g_port == 0) {
    return;
  }
  /* ipc_recv() returns the payload length on success, not zero: only a
   * zero-length message would look like IPC_OK. The M6 WM loop tests
   * >= 0 for the same reason. */
  while (n < 8u && ipc_recv(g_port, &msg, 0) >= 0) {
    handle(&msg);
    n++;
  }
}

#else /* IPC or WM disabled */

void sysinfo_init(void) {}
void sysinfo_tick(void) {}

#endif
