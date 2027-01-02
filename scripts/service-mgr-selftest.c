/**
 * Host selftest for the self-hosted service manager (kernel/service_mgr.c).
 *
 * Drives the real implementation with mocked FTP/SMB/daemon/VFS backends:
 * defaults, start/stop/restart, autostart persistence in services.cfg,
 * failed starts, corrupted config fallback and invalid arguments.
 */
#include <stdio.h>
#include <string.h>

#include "service_mgr.h"
#include "nvus_paths.h"
#include "apps.h"
#include "sched.h"
#include "net.h"
#include "vfs.h"

static int checks;
static int failures;

#define CHECK(cond, msg) do { \
  checks++; \
  if (!(cond)) { \
    failures++; \
    printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, msg); \
  } \
} while (0)

/* ---- mock config storage ---------------------------------------------- */
static unsigned char g_cfg[128];
static UINT32 g_cfg_len;
static int g_cfg_present;
static int g_persistent = 1;
static int g_fail_write;
static int g_write_count;
static vfs_fs_t g_fs;

vfs_fs_t *vfs_root(void) { return &g_fs; }
int vfs_root_persistent(void) { return g_persistent; }

int vfs_read_file(vfs_fs_t *fs, const char *path, void *buf, UINT32 len) {
  (void)fs;
  if (!path || strcmp(path, NVUS_SERVICES_FILE) != 0) return -1;
  if (!g_cfg_present || g_cfg_len != len) return -1;
  memcpy(buf, g_cfg, len);
  return 0;
}

int vfs_write_file(vfs_fs_t *fs, const char *path, const void *buf, UINT32 len) {
  (void)fs;
  if (!path || strcmp(path, NVUS_SERVICES_FILE) != 0) return -1;
  if (g_fail_write) return -1;
  if (len > sizeof(g_cfg)) return -1;
  memcpy(g_cfg, buf, len);
  g_cfg_len = len;
  g_cfg_present = 1;
  g_write_count++;
  return 0;
}

/* ---- mock kernel logging ---------------------------------------------- */
static char g_log[2048];
static UINT32 g_log_len;

void kputs(const char *s) {
  if (!s) return;
  while (*s && g_log_len + 1 < sizeof(g_log)) g_log[g_log_len++] = *s++;
  g_log[g_log_len] = 0;
}

void kputs_dec(UINT64 v) {
  char tmp[24];
  int n = 0;
  if (v == 0) { kputs("0"); return; }
  while (v && n < 23) { tmp[n++] = (char)('0' + (v % 10)); v /= 10; }
  while (n > 0) { char c[2]; c[0] = tmp[--n]; c[1] = 0; kputs(c); }
}

/* ---- mock network servers --------------------------------------------- */
static int g_net_ok = 1;
static int g_ftp_active;
static UINT16 g_ftp_port;
static UINT32 g_ftp_commands;
static int g_smb_active;
static UINT16 g_smb_port;
static UINT32 g_smb_requests;

int net_ftp_start(UINT16 port) {
  if (!g_net_ok) return -1;
  g_ftp_active = 1;
  g_ftp_port = port;
  return 0;
}
void net_ftp_stop(void) { g_ftp_active = 0; }
int net_ftp_active(void) { return g_ftp_active; }
UINT16 net_ftp_port(void) { return g_ftp_port; }
UINT32 net_ftp_commands(void) { return g_ftp_commands; }

int net_smb_start(UINT16 port) {
  if (!g_net_ok) return -1;
  g_smb_active = 1;
  g_smb_port = port;
  return 0;
}
void net_smb_stop(void) { g_smb_active = 0; }
int net_smb_active(void) { return g_smb_active; }
UINT16 net_smb_port(void) { return g_smb_port; }
UINT32 net_smb_requests(void) { return g_smb_requests; }

/* ---- mock user-space daemon ------------------------------------------- */
static task_t g_fake_task;
static UINT64 g_app_pid;
static int g_app_launch_fail;

int apps_launch_service(const char *name) {
  if (!name || strcmp(name, "novusd") != 0) return -101;
  if (g_app_pid != 0) return APPS_ERUNNING;
  if (g_app_launch_fail) return -1;
  g_app_pid = 77;
  g_fake_task.pid = 77;
  strcpy(g_fake_task.name, "novusd");
  return 0;
}

task_t *sched_find_name(const char *name) {
  if (!name || strcmp(name, "novusd") != 0 || g_app_pid == 0) return 0;
  return &g_fake_task;
}

int sched_kill(UINT64 pid) {
  if (g_app_pid != 0 && pid == g_app_pid) {
    g_app_pid = 0;
    g_fake_task.pid = 0;
    return 0;
  }
  return -1;
}

static void reset_world(void) {
  memset(g_cfg, 0, sizeof(g_cfg));
  g_cfg_len = 0;
  g_cfg_present = 0;
  g_persistent = 1;
  g_fail_write = 0;
  g_write_count = 0;
  g_net_ok = 1;
  g_ftp_active = 0;
  g_ftp_port = 0;
  g_ftp_commands = 0;
  g_smb_active = 0;
  g_smb_port = 0;
  g_smb_requests = 0;
  g_app_pid = 0;
  g_app_launch_fail = 0;
  memset(&g_fake_task, 0, sizeof(g_fake_task));
  g_log_len = 0;
  g_log[0] = 0;
}

static int lookup(const char *name, svc_mgr_status_t *st) {
  UINT32 i;
  for (i = 0; i < service_mgr_count(); i++) {
    if (service_mgr_get_status(i, st) == SVC_MGR_OK &&
        strcmp(st->name, name) == 0) return (int)i;
  }
  return -1;
}

int main(void) {
  svc_mgr_status_t st;
  UINT32 i;
  int idx;

  /* 1. Defaults on a fresh system: three services, stopped, autostart off. */
  reset_world();
  service_mgr_init();
  CHECK(service_mgr_count() == 3, "three built-in services");
  CHECK(lookup("ftpd", &st) == 0 && st.state == SVC_MGR_STATE_STOPPED &&
        st.autostart == 0 && st.port == 21 && st.pid == 0,
        "ftpd default status");
  CHECK(lookup("smbd", &st) == 1 && st.state == SVC_MGR_STATE_STOPPED &&
        st.autostart == 0 && st.port == 445, "smbd default status");
  CHECK(lookup("novusd", &st) == 2 && st.state == SVC_MGR_STATE_STOPPED &&
        st.autostart == 0 && st.port == 0, "novusd default status");
  CHECK(strstr(st.desc, "NovusDefender") != 0, "novusd description");
  CHECK(service_mgr_get_status(3, &st) == SVC_MGR_EINVAL, "invalid index status");
  CHECK(service_mgr_get_status(0, 0) == SVC_MGR_EINVAL, "null status output");

  /* 2. Live root: start/stop/counters work, preferences stay in memory. */
  reset_world();
  g_persistent = 0;
  service_mgr_init();
  CHECK(service_mgr_start(0, 2121) == SVC_MGR_OK, "live ftpd start");
  CHECK(lookup("ftpd", &st) == 0 && st.state == SVC_MGR_STATE_RUNNING &&
        st.port == 2121 && st.starts == 1, "live ftpd running status");
  CHECK(service_mgr_start(0, 0) == SVC_MGR_EBUSY, "double start busy");
  g_ftp_commands = 5;
  CHECK(lookup("ftpd", &st) == 0 && st.activity == 5, "ftpd activity counter");
  CHECK(service_mgr_stop(0) == SVC_MGR_OK, "live ftpd stop");
  CHECK(lookup("ftpd", &st) == 0 && st.state == SVC_MGR_STATE_STOPPED &&
        st.stops == 1, "live ftpd stopped status");
  CHECK(service_mgr_set_autostart(0, 1) == SVC_MGR_OK, "live autostart memory");
  CHECK(lookup("ftpd", &st) == 0 && st.autostart == 1, "live autostart visible");
  CHECK(g_cfg_present == 0 && g_write_count == 0, "live root never writes config");
  /* Autostart still works from in-memory preference on live media. */
  service_mgr_autostart();
  CHECK(lookup("ftpd", &st) == 0 && st.state == SVC_MGR_STATE_RUNNING,
        "live autostart starts ftpd");
  CHECK(lookup("smbd", &st) == 1 && st.state == SVC_MGR_STATE_STOPPED,
        "live autostart leaves disabled smbd stopped");

  /* 3. Persistent root: set-port/enable write services.cfg and survive init. */
  reset_world();
  service_mgr_init();
  CHECK(service_mgr_set_port(0, 2121) == SVC_MGR_OK, "set ftpd port");
  CHECK(g_cfg_present == 1 && g_cfg_len == 40, "services.cfg written (40 bytes)");
  CHECK(g_cfg[0] == 'S' && g_cfg[1] == 'V' && g_cfg[2] == 'C' && g_cfg[3] == 'M',
        "services.cfg magic bytes");
  CHECK(g_cfg[4] == 1 && g_cfg[6] == 3, "services.cfg version and count");
  CHECK(g_cfg[8] == 0 && g_cfg[9] == 0 && g_cfg[10] == (2121 & 0xFF) &&
        g_cfg[11] == (2121 >> 8), "services.cfg slot0 port");
  CHECK(service_mgr_start(0, 0) == SVC_MGR_OK, "persisted port start");
  CHECK(g_ftp_port == 2121, "ftpd bound persisted port 2121");
  CHECK(service_mgr_set_port(0, 2021) == SVC_MGR_EBUSY,
        "set-port refused while running");
  CHECK(service_mgr_stop(0) == SVC_MGR_OK, "stop ftpd");
  CHECK(service_mgr_set_port(0, 2021) == SVC_MGR_OK, "set ftpd port while stopped");
  CHECK(service_mgr_set_autostart(0, 1) == SVC_MGR_OK, "enable ftpd autostart");
  CHECK(service_mgr_set_autostart(1, 1) == SVC_MGR_OK, "enable smbd autostart");
  CHECK(service_mgr_set_autostart(2, 1) == SVC_MGR_OK, "enable novusd autostart");
  CHECK(service_mgr_set_port(1, 0) == SVC_MGR_EINVAL, "port zero invalid");
  CHECK(service_mgr_set_port(2, 999) == SVC_MGR_EINVAL, "app service has no port");
  /* Simulate reboot: init reloads slots and resets runtime counters. */
  g_ftp_active = 0;
  g_smb_active = 0;
  g_app_pid = 0;
  service_mgr_init();
  CHECK(lookup("ftpd", &st) == 0 && st.autostart == 1 && st.port == 2021 &&
        st.state == SVC_MGR_STATE_STOPPED && st.starts == 0,
        "ftpd preferences survive reboot");
  CHECK(lookup("smbd", &st) == 1 && st.autostart == 1 && st.port == 445,
        "smbd autostart survives reboot");
  CHECK(lookup("novusd", &st) == 2 && st.autostart == 1,
        "novusd autostart survives reboot");
  CHECK(g_write_count >= 1, "config writes counted");
  service_mgr_autostart();
  CHECK(lookup("ftpd", &st) == 0 && st.state == SVC_MGR_STATE_RUNNING &&
        st.port == 2021 && st.starts == 1, "autostart ftpd on saved port");
  CHECK(lookup("smbd", &st) == 1 && st.state == SVC_MGR_STATE_RUNNING &&
        st.port == 445 && st.starts == 1, "autostart smbd on default port");
  CHECK(lookup("novusd", &st) == 2 && st.state == SVC_MGR_STATE_RUNNING &&
        st.pid == 77 && st.starts == 1, "autostart novusd daemon");
  CHECK(strstr(g_log, "autostart ftpd ok") != 0, "autostart logs to kernel log");

  /* 4. Restart and failure tracking on both server kinds and daemons. */
  g_ftp_commands = 11;
  g_smb_requests = 9;
  CHECK(lookup("ftpd", &st) == 0 && st.activity == 11, "ftpd activity after start");
  CHECK(lookup("smbd", &st) == 1 && st.activity == 9, "smbd activity after start");
  CHECK(service_mgr_restart(0, 2122) == SVC_MGR_OK, "restart ftpd new port");
  CHECK(lookup("ftpd", &st) == 0 && st.state == SVC_MGR_STATE_RUNNING &&
        st.port == 2122 && st.stops == 1 && st.starts == 2,
        "restarted ftpd status");
  CHECK(service_mgr_set_autostart(0, 0) == SVC_MGR_OK, "disable autostart");
  service_mgr_init();
  CHECK(g_cfg_present == 1 && lookup("ftpd", &st) == 0,
        "config still loads");

  reset_world();
  service_mgr_init();
  service_mgr_set_port(0, 2121);
  service_mgr_set_autostart(0, 1);
  service_mgr_set_autostart(1, 1);
  service_mgr_set_autostart(2, 1);
  service_mgr_start(0, 0);
  service_mgr_start(1, 0);
  service_mgr_start(2, 0);
  g_net_ok = 0;
  CHECK(service_mgr_restart(0, 0) == SVC_MGR_EFAIL, "restart fails without link");
  CHECK(lookup("ftpd", &st) == 0 && st.state == SVC_MGR_STATE_FAILED &&
        st.failures == 1 && st.last_error == -1, "failed state recorded");
  CHECK(service_mgr_start(0, 0) == SVC_MGR_EFAIL, "start fails without link");
  CHECK(lookup("ftpd", &st) == 0 && st.failures == 2, "second failure counted");
  g_net_ok = 1;
  CHECK(service_mgr_start(0, 0) == SVC_MGR_OK, "recover after link returns");
  CHECK(lookup("ftpd", &st) == 0 && st.state == SVC_MGR_STATE_RUNNING &&
        st.last_error == 0 && st.failures == 2, "recovered status");
  CHECK(service_mgr_stop(1) == SVC_MGR_OK, "stop smbd");
  CHECK(service_mgr_stop(1) == SVC_MGR_OK, "stop smbd idempotent");
  CHECK(lookup("smbd", &st) == 1 && st.stops == 1, "idempotent stop not counted");
  CHECK(service_mgr_stop(2) == SVC_MGR_OK, "stop novusd");
  CHECK(g_app_pid == 0, "novusd task killed");
  CHECK(service_mgr_stop(2) == SVC_MGR_OK, "stop stopped novusd idempotent");
  g_app_launch_fail = 1;
  CHECK(service_mgr_start(2, 0) == SVC_MGR_EFAIL, "daemon launch failure");
  CHECK(lookup("novusd", &st) == 2 && st.state == SVC_MGR_STATE_FAILED &&
        st.failures == 1 && st.last_error == -1, "daemon failure recorded");
  g_app_launch_fail = 0;
  CHECK(service_mgr_start(2, 0) == SVC_MGR_OK, "daemon recovery");
  CHECK(service_mgr_restart(2, 0) == SVC_MGR_OK, "daemon restart");
  CHECK(g_app_pid == 77 && lookup("novusd", &st) == 2 &&
        st.state == SVC_MGR_STATE_RUNNING, "daemon running after restart");
  CHECK(service_mgr_restart(3, 0) == SVC_MGR_EINVAL, "restart invalid index");
  CHECK(service_mgr_start(3, 0) == SVC_MGR_EINVAL, "start invalid index");
  CHECK(service_mgr_stop(3) == SVC_MGR_EINVAL, "stop invalid index");
  CHECK(service_mgr_set_autostart(3, 1) == SVC_MGR_EINVAL, "autostart invalid index");
  CHECK(service_mgr_set_port(3, 100) == SVC_MGR_EINVAL, "set-port invalid index");
  /* set_autostart normalizes truthy values to 1. */
  CHECK(service_mgr_set_autostart(0, 7) == SVC_MGR_OK, "autostart truthy");
  CHECK(lookup("ftpd", &st) == 0 && st.autostart == 1, "autostart normalized");

  /* 5. Corrupt configuration files fall back to defaults. */
  reset_world();
  service_mgr_init();
  service_mgr_set_port(0, 2200);
  service_mgr_set_autostart(0, 1);
  {
    unsigned char good[128];
    UINT32 good_len = g_cfg_len;
    memcpy(good, g_cfg, sizeof(good));
    /* bad magic */
    memcpy(g_cfg, good, good_len);
    g_cfg[0] = 'X';
    service_mgr_init();
    CHECK(lookup("ftpd", &st) == 0 && st.port == 21 && st.autostart == 0,
          "bad magic falls back to defaults");
    /* bad version */
    memcpy(g_cfg, good, good_len);
    g_cfg[4] = 9;
    service_mgr_init();
    CHECK(lookup("ftpd", &st) == 0 && st.port == 21 && st.autostart == 0,
          "bad version falls back to defaults");
    /* bad count */
    memcpy(g_cfg, good, good_len);
    g_cfg[6] = 2;
    service_mgr_init();
    CHECK(lookup("ftpd", &st) == 0 && st.port == 21 && st.autostart == 0,
          "bad count falls back to defaults");
    /* bad autostart byte */
    memcpy(g_cfg, good, good_len);
    g_cfg[8] = 2;
    service_mgr_init();
    CHECK(lookup("ftpd", &st) == 0 && st.port == 21 && st.autostart == 0,
          "bad autostart falls back to defaults");
    /* zero port for a network service */
    memcpy(g_cfg, good, good_len);
    g_cfg[10] = 0;
    g_cfg[11] = 0;
    service_mgr_init();
    CHECK(lookup("ftpd", &st) == 0 && st.port == 21 && st.autostart == 0,
          "zero network port falls back to defaults");
    /* short file (present flag but wrong length) */
    memcpy(g_cfg, good, good_len);
    g_cfg_len = 12;
    service_mgr_init();
    CHECK(lookup("ftpd", &st) == 0 && st.port == 21 && st.autostart == 0,
          "short services.cfg falls back to defaults");
    CHECK(strstr(g_log, "invalid services.cfg") != 0,
          "corrupt config logs a warning");
  }

  /* 6. Write failure is logged without corrupting in-memory runtime state. */
  reset_world();
  service_mgr_init();
  g_fail_write = 1;
  CHECK(service_mgr_set_port(0, 2123) == SVC_MGR_OK, "set-port succeeds in memory");
  CHECK(lookup("ftpd", &st) == 0 && st.port == 2123, "port updated in memory");
  CHECK(strstr(g_log, "failed to save services.cfg") != 0,
        "write failure is logged");
  g_fail_write = 0;
  CHECK(service_mgr_start(0, 0) == SVC_MGR_OK && g_ftp_port == 2123,
        "in-memory port still used after save failure");

  (void)i;
  (void)idx;
  printf("service-mgr-selftest: %d checks, %d failures\n", checks, failures);
  printf("%s\n", failures == 0 ? "PASS" : "FAIL");
  return failures == 0 ? 0 : 1;
}
