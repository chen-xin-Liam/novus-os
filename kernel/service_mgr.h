/**
 * Novus OS - self-hosted service manager.
 *
 * Tracks the built-in background services (the in-kernel FTP and SMB servers
 * and user-space daemons such as NovusDefender) in one place, persists their
 * autostart/port preferences, and exposes start/stop/restart/status through
 * SYS_SVCMGR and the shell `svcmgr` command.
 */
#ifndef NOVUS_SERVICE_MGR_H
#define NOVUS_SERVICE_MGR_H

#include "kernel.h"

#define SVC_MGR_MAX 8u

#define SVC_MGR_OK     0
#define SVC_MGR_EFAIL  (-1)
#define SVC_MGR_EINVAL (-2)
#define SVC_MGR_EBUSY  (-9)

#define SVC_MGR_STATE_STOPPED 0u
#define SVC_MGR_STATE_RUNNING 1u
#define SVC_MGR_STATE_FAILED  2u

typedef struct {
  UINT32 index;
  UINT32 state;
  UINT32 autostart;
  UINT32 port;
  UINT32 pid;
  UINT32 starts;
  UINT32 stops;
  UINT32 failures;
  INT32  last_error;
  UINT32 activity;
  char   name[16];
  char   desc[48];
} svc_mgr_status_t;

void   service_mgr_init(void);
void   service_mgr_autostart(void);
UINT32 service_mgr_count(void);
INT64  service_mgr_get_status(UINT32 index, svc_mgr_status_t *out);
INT64  service_mgr_start(UINT32 index, UINT16 port);
INT64  service_mgr_stop(UINT32 index);
INT64  service_mgr_restart(UINT32 index, UINT16 port);
INT64  service_mgr_set_autostart(UINT32 index, int on);
INT64  service_mgr_set_port(UINT32 index, UINT16 port);

#endif /* NOVUS_SERVICE_MGR_H */
