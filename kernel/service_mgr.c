/**
 * Novus OS - self-hosted service manager (see service_mgr.h).
 */
#include "service_mgr.h"
#include "nvus_paths.h"
#include "apps.h"
#include "sched.h"
#include "net.h"
#include "../fs/vfs.h"

#define SVCM_MAGIC   0x4D435653u /* "SVCM" little-endian */
#define SVCM_VERSION 1u

typedef enum {
  SVC_KIND_FTPD = 0,
  SVC_KIND_SMBD = 1,
  SVC_KIND_APP  = 2,
} svc_kind_t;

typedef struct {
  const char *name;
  const char *desc;
  UINT8       kind;
  UINT16      default_port;
} svc_def_t;

static const svc_def_t g_defs[] = {
  {"ftpd",   "Built-in FTP server",            SVC_KIND_FTPD, 21},
  {"smbd",   "Built-in SMB2 file server",      SVC_KIND_SMBD, 445},
  {"novusd", "NovusDefender realtime daemon",  SVC_KIND_APP,  0},
};

#define SVC_COUNT ((UINT32)(sizeof(g_defs) / sizeof(g_defs[0])))

typedef struct {
  UINT8  autostart;
  UINT8  reserved;
  UINT16 port;
} svc_slot_t;

typedef struct {
  UINT32     magic;
  UINT16     version;
  UINT16     count;
  svc_slot_t slots[SVC_MGR_MAX];
} svc_mgr_disk_t;

typedef struct {
  UINT8  autostart;
  UINT16 port;
  UINT8  state;
  INT32  last_error;
  UINT32 starts;
  UINT32 stops;
  UINT32 failures;
} svc_rt_t;

static svc_rt_t g_rt[SVC_MGR_MAX];
static int      g_inited;

static void copy_bounded(char *dst, UINT32 cap, const char *src) {
  UINT32 i = 0;
  if (!dst || cap == 0) return;
  if (src) {
    while (i + 1 < cap && src[i]) {
      dst[i] = src[i];
      i++;
    }
  }
  dst[i] = 0;
}

static int slot_valid(const svc_def_t *def, const svc_slot_t *s) {
  if (!def || !s) return 0;
  if (s->autostart > 1) return 0;
  if (def->kind == SVC_KIND_FTPD || def->kind == SVC_KIND_SMBD) {
    if (s->port == 0) return 0;
  }
  return 1;
}

static void reset_defaults(void) {
  UINT32 i;
  memset(g_rt, 0, sizeof(g_rt));
  for (i = 0; i < SVC_COUNT; i++) {
    g_rt[i].autostart = 0;
    g_rt[i].port = g_defs[i].default_port;
    g_rt[i].state = SVC_MGR_STATE_STOPPED;
    g_rt[i].last_error = 0;
  }
}

static void load_cfg(void) {
  vfs_fs_t *fs;
  svc_mgr_disk_t d;
  UINT32 i;
  if (!vfs_root_persistent()) return;
  fs = vfs_root();
  if (!fs) return;
  if (vfs_read_file(fs, NVUS_SERVICES_FILE, &d, (UINT32)sizeof(d)) != 0) return;
  if (d.magic != SVCM_MAGIC ||
      d.version != SVCM_VERSION || d.count != SVC_COUNT) {
    kputs("[SVCMGR] invalid services.cfg, using defaults\n");
    return;
  }
  for (i = 0; i < SVC_COUNT; i++) {
    if (!slot_valid(&g_defs[i], &d.slots[i])) {
      kputs("[SVCMGR] invalid services.cfg, using defaults\n");
      reset_defaults();
      return;
    }
  }
  for (i = 0; i < SVC_COUNT; i++) {
    g_rt[i].autostart = d.slots[i].autostart;
    g_rt[i].port = d.slots[i].port;
  }
}

static void save_cfg(void) {
  vfs_fs_t *fs;
  svc_mgr_disk_t d;
  UINT32 i;
  if (!vfs_root_persistent()) return;
  fs = vfs_root();
  if (!fs) return;
  memset(&d, 0, sizeof(d));
  d.magic = SVCM_MAGIC;
  d.version = SVCM_VERSION;
  d.count = (UINT16)SVC_COUNT;
  for (i = 0; i < SVC_COUNT; i++) {
    d.slots[i].autostart = g_rt[i].autostart;
    d.slots[i].port = g_rt[i].port;
  }
  if (vfs_write_file(fs, NVUS_SERVICES_FILE, &d, (UINT32)sizeof(d)) != 0) {
    kputs("[SVCMGR] failed to save services.cfg\n");
  }
}

static void ensure_init(void) {
  if (!g_inited) service_mgr_init();
}

void service_mgr_init(void) {
  reset_defaults();
  g_inited = 1;
  load_cfg();
  kputs("[SVCMGR] services=");
  kputs_dec(SVC_COUNT);
  kputs("\n");
}

static int svc_running(const svc_def_t *def) {
  if (!def) return 0;
  if (def->kind == SVC_KIND_FTPD) return net_ftp_active() != 0;
  if (def->kind == SVC_KIND_SMBD) return net_smb_active() != 0;
  return sched_find_name(def->name) != 0;
}

static UINT16 svc_active_port(const svc_def_t *def) {
  if (!def) return 0;
  if (def->kind == SVC_KIND_FTPD) return (UINT16)net_ftp_port();
  if (def->kind == SVC_KIND_SMBD) return (UINT16)net_smb_port();
  return 0;
}

static UINT32 svc_activity(const svc_def_t *def) {
  if (!def) return 0;
  if (def->kind == SVC_KIND_FTPD) return (UINT32)net_ftp_commands();
  if (def->kind == SVC_KIND_SMBD) return (UINT32)net_smb_requests();
  return 0;
}

static UINT32 svc_pid(const svc_def_t *def) {
  task_t *t;
  if (!def || def->kind != SVC_KIND_APP) return 0;
  t = sched_find_name(def->name);
  return t ? t->pid : 0;
}

UINT32 service_mgr_count(void) {
  return SVC_COUNT;
}

INT64 service_mgr_get_status(UINT32 index, svc_mgr_status_t *out) {
  const svc_def_t *def;
  svc_rt_t *rt;
  int run;
  if (!out) return SVC_MGR_EINVAL;
  ensure_init();
  if (index >= SVC_COUNT) return SVC_MGR_EINVAL;
  def = &g_defs[index];
  rt = &g_rt[index];
  memset(out, 0, sizeof(*out));
  run = svc_running(def);
  if (run) {
    rt->state = SVC_MGR_STATE_RUNNING;
  } else if (rt->state == SVC_MGR_STATE_RUNNING) {
    rt->state = SVC_MGR_STATE_STOPPED;
  }
  out->index = index;
  out->state = run ? SVC_MGR_STATE_RUNNING
                   : (rt->state == SVC_MGR_STATE_FAILED
                      ? SVC_MGR_STATE_FAILED : SVC_MGR_STATE_STOPPED);
  out->autostart = rt->autostart ? 1u : 0u;
  out->port = run ? (UINT32)svc_active_port(def) : (UINT32)rt->port;
  out->pid = svc_pid(def);
  out->starts = rt->starts;
  out->stops = rt->stops;
  out->failures = rt->failures;
  out->last_error = rt->last_error;
  out->activity = svc_activity(def);
  copy_bounded(out->name, sizeof(out->name), def->name);
  copy_bounded(out->desc, sizeof(out->desc), def->desc);
  return SVC_MGR_OK;
}

INT64 service_mgr_start(UINT32 index, UINT16 port) {
  const svc_def_t *def;
  svc_rt_t *rt;
  UINT16 p;
  int rc;
  ensure_init();
  if (index >= SVC_COUNT) return SVC_MGR_EINVAL;
  def = &g_defs[index];
  rt = &g_rt[index];
  if (svc_running(def)) return SVC_MGR_EBUSY;
  if (def->kind == SVC_KIND_APP) {
    rc = apps_launch_service(def->name);
    if (rc == 0 || rc == APPS_ERUNNING) {
      rt->state = SVC_MGR_STATE_RUNNING;
      rt->last_error = 0;
      rt->starts++;
      return SVC_MGR_OK;
    }
    rt->state = SVC_MGR_STATE_FAILED;
    rt->last_error = rc;
    rt->failures++;
    return SVC_MGR_EFAIL;
  }
  p = port ? port : rt->port;
  if (p == 0) p = def->default_port;
  rc = (def->kind == SVC_KIND_FTPD) ? net_ftp_start(p) : net_smb_start(p);
  if (rc != 0) {
    rt->state = SVC_MGR_STATE_FAILED;
    rt->last_error = rc;
    rt->failures++;
    return SVC_MGR_EFAIL;
  }
  if (rt->port != p) {
    rt->port = p;
    save_cfg();
  }
  rt->state = SVC_MGR_STATE_RUNNING;
  rt->last_error = 0;
  rt->starts++;
  return SVC_MGR_OK;
}

INT64 service_mgr_stop(UINT32 index) {
  const svc_def_t *def;
  svc_rt_t *rt;
  ensure_init();
  if (index >= SVC_COUNT) return SVC_MGR_EINVAL;
  def = &g_defs[index];
  rt = &g_rt[index];
  if (def->kind == SVC_KIND_APP) {
    task_t *t = sched_find_name(def->name);
    if (t) {
      int rc = sched_kill(t->pid);
      if (rc != 0) {
        rt->last_error = rc;
        return SVC_MGR_EFAIL;
      }
      rt->state = SVC_MGR_STATE_STOPPED;
      rt->last_error = 0;
      rt->stops++;
    } else {
      rt->state = SVC_MGR_STATE_STOPPED;
    }
    return SVC_MGR_OK;
  }
  if (!svc_running(def)) {
    rt->state = SVC_MGR_STATE_STOPPED;
    return SVC_MGR_OK;
  }
  if (def->kind == SVC_KIND_FTPD) net_ftp_stop();
  else net_smb_stop();
  rt->state = SVC_MGR_STATE_STOPPED;
  rt->last_error = 0;
  rt->stops++;
  return SVC_MGR_OK;
}

INT64 service_mgr_restart(UINT32 index, UINT16 port) {
  INT64 rc;
  if (index >= SVC_COUNT) return SVC_MGR_EINVAL;
  rc = service_mgr_stop(index);
  if (rc != SVC_MGR_OK) return rc;
  return service_mgr_start(index, port);
}

INT64 service_mgr_set_autostart(UINT32 index, int on) {
  ensure_init();
  if (index >= SVC_COUNT) return SVC_MGR_EINVAL;
  g_rt[index].autostart = on ? 1u : 0u;
  save_cfg();
  return SVC_MGR_OK;
}

INT64 service_mgr_set_port(UINT32 index, UINT16 port) {
  const svc_def_t *def;
  ensure_init();
  if (index >= SVC_COUNT) return SVC_MGR_EINVAL;
  def = &g_defs[index];
  if (def->kind == SVC_KIND_APP || port == 0) return SVC_MGR_EINVAL;
  if (svc_running(def)) return SVC_MGR_EBUSY;
  g_rt[index].port = port;
  save_cfg();
  return SVC_MGR_OK;
}

void service_mgr_autostart(void) {
  UINT32 i;
  ensure_init();
  for (i = 0; i < SVC_COUNT; i++) {
    if (!g_rt[i].autostart) continue;
    INT64 rc = service_mgr_start(i, 0);
    kputs("[SVCMGR] autostart ");
    kputs(g_defs[i].name);
    if (rc == SVC_MGR_OK) {
      kputs(" ok\n");
    } else {
      kputs(" failed rc=");
      kputs_dec((UINT32)(-rc));
      kputs("\n");
    }
  }
}
