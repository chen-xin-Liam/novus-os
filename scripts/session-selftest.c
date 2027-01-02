/**
 * Host selftest for Novus OS session management (kernel/session.c).
 *
 * Covers the v2 multi-account database, first-boot setup gate, login,
 * lock/unlock with the five-attempt lockout, user switching, logout,
 * add-user limits, legacy v1 record migration, corrupted-record recovery,
 * live-medium restrictions, and the manager/OOBE/console caller gates.
 */
#include <stdio.h>
#include <string.h>

#include "session.h"
#include "nvus_paths.h"
#include "sched.h"
#include "apps.h"
#include "terms.h"
#include "boot_menu.h"
#include "shared_mem.h"
#include "nuc.h"
#include "vfs.h"
#include "../lib/novuslib_rs.h"

static int checks;
static int failures;

#define CHECK(cond, msg) do { \
  checks++; \
  if (!(cond)) { \
    failures++; \
    printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, msg); \
  } \
} while (0)

#define PID_MGR   100u
#define PID_OOBE  101u
#define PID_SHELL 102u
#define PID_APP   200u

/* ---- mock kernel logging ---------------------------------------------- */
static char g_log[8192];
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

/* Deterministic host hash stub with enough avalanche for password tests. */
VOID novus_rs_sha256(const UINT8 *data, UINT64 len, UINT8 *out) {
  UINT32 h = 2166136261u;
  UINT64 i;

  for (i = 0; i < len; i++) {
    h ^= data[i];
    h *= 16777619u;
  }
  for (i = 0; i < 32; i++) {
    h ^= h >> 13;
    h *= 0x5bd1e995u;
    h ^= h >> 15;
    out[i] = (UINT8)(h ^ (UINT32)(i * 37u));
  }
}

/* ---- mock VFS --------------------------------------------------------- */
static vfs_fs_t g_fs;
static unsigned char g_file[512];
static UINT32 g_file_size;
static int g_file_present;
static int g_persistent = 1;
static int g_write_fail;
static int g_mkdir_rc;
static UINT32 g_write_count;

vfs_fs_t *vfs_root(void) { return &g_fs; }
int vfs_root_persistent(void) { return g_persistent; }

UINT32 vfs_lookup_path(vfs_fs_t *fs, const char *path) {
  (void)fs;
  if (!path || strcmp(path, NVUS_USERS_DB_FILE) != 0) return 0u;
  return g_file_present ? 7u : 0u;
}

int vfs_read_file(vfs_fs_t *fs, const char *path, void *buf, UINT32 len) {
  (void)fs;
  if (!path || strcmp(path, NVUS_USERS_DB_FILE) != 0) return -1;
  if (!g_file_present || g_file_size != len) return -1;
  memcpy(buf, g_file, len);
  return 0;
}

int vfs_write_file(vfs_fs_t *fs, const char *path, const void *buf, UINT32 len) {
  (void)fs;
  if (!path || strcmp(path, NVUS_USERS_DB_FILE) != 0) return -1;
  if (g_write_fail) return -4;
  if (len > sizeof(g_file)) return -4;
  memcpy(g_file, buf, len);
  g_file_size = len;
  g_file_present = 1;
  g_write_count++;
  return 0;
}

int vfs_mkdir_path(vfs_fs_t *fs, const char *path) {
  (void)fs;
  (void)path;
  return g_mkdir_rc;
}

static int mock_stat(vfs_fs_t *fs, UINT32 ino, UINT64 *size, UINT16 *mode) {
  (void)fs;
  if (ino != 7u || !g_file_present) return -1;
  if (size) *size = g_file_size;
  if (mode) *mode = 0;
  return 0;
}

/* ---- mock terms, scheduler, apps -------------------------------------- */
int g_console_session = 1;
static int g_terms;
static UINT64 g_ticks;
static int g_launch_calls;
static int g_fileman_alive = 1;
static int g_kill_calls;

int terms_accepted(void) { return g_terms; }
void terms_accept(void) { g_terms = 1; }
int terms_live(void) { return !g_persistent; }

UINT64 sched_ticks(void) { return g_ticks; }

static task_t g_task_session;
static task_t g_task_oobe;
static task_t g_task_nsh;

task_t *sched_find_name(const char *name) {
  if (!name) return 0;
  if (strcmp(name, "session") == 0) return &g_task_session;
  if (strcmp(name, "oobe") == 0) return &g_task_oobe;
  if (strcmp(name, "nsh") == 0) return &g_task_nsh;
  return 0;
}

UINT32 sched_task_count(void) { return g_fileman_alive ? 2u : 1u; }

int sched_task_info(UINT32 idx, sched_info_t *out) {
  if (out == 0) return -1;
  memset(out, 0, sizeof(*out));
  if (idx == 0u) {
    if (!g_fileman_alive) return -1;
    out->pid = 201u;
    out->state = 0u;
    strcpy(out->name, "fileman");
    return 0;
  }
  if (idx == 1u) {
    out->pid = PID_MGR;
    out->state = 0u;
    strcpy(out->name, "session");
    return 0;
  }
  return -1;
}

int sched_kill(UINT64 pid) {
  if (pid == 201u && g_fileman_alive) {
    g_fileman_alive = 0;
    g_kill_calls++;
    return 0;
  }
  return -1;
}

int apps_launch(UINT32 i) {
  g_launch_calls++;
  if (i == 0u) g_fileman_alive = 1;
  return 0;
}

static shared_mem_t g_shm;
shared_mem_t *shared_mem_get(void) {
  memset(&g_shm, 0, sizeof(g_shm));
  return &g_shm;
}

int nuc_load(const void *img, UINT64 size, const char *name) {
  (void)img;
  (void)size;
  (void)name;
  return 0;
}

/* ---- helpers ---------------------------------------------------------- */
static session_req_t make_req(UINT8 op, const char *name, const char *pass) {
  session_req_t r;

  memset(&r, 0, sizeof(r));
  r.op = op;
  if (name) {
    r.name_len = (UINT8)strlen(name);
    memcpy(r.username, name, r.name_len + 1u);
  }
  if (pass) {
    r.pass_len = (UINT8)strlen(pass);
    memcpy(r.password, pass, r.pass_len + 1u);
  }
  return r;
}

static int call(UINT8 op, const char *name, const char *pass, UINT64 pid) {
  session_req_t r = make_req(op, name, pass);
  return session_handle(&r, pid);
}

static void reset_env(void) {
  memset(&g_fs, 0, sizeof(g_fs));
  g_fs.stat = mock_stat;
  memset(g_file, 0, sizeof(g_file));
  g_file_size = 0;
  g_file_present = 0;
  g_persistent = 1;
  g_write_fail = 0;
  g_mkdir_rc = 0;
  g_write_count = 0;
  g_log[0] = 0;
  g_log_len = 0;
  g_terms = 0;
  g_ticks = 0;
  g_launch_calls = 0;
  g_fileman_alive = 1;
  g_kill_calls = 0;
  g_console_session = 1;
  memset(&g_task_session, 0, sizeof(g_task_session));
  memset(&g_task_oobe, 0, sizeof(g_task_oobe));
  memset(&g_task_nsh, 0, sizeof(g_task_nsh));
  g_task_session.pid = PID_MGR;
  strcpy(g_task_session.name, "session");
  g_task_oobe.pid = PID_OOBE;
  strcpy(g_task_oobe.name, "oobe");
  g_task_nsh.pid = PID_SHELL;
  strcpy(g_task_nsh.name, "nsh");
}

static int state_of(void) {
  return call(SESSION_OP_STATE, "", "", PID_MGR);
}

static int whoami_is(const char *want) {
  session_req_t r = make_req(SESSION_OP_WHOAMI, "", "");
  int n = session_handle(&r, PID_MGR);

  return n == (int)strlen(want) && strcmp(r.username, want) == 0;
}

int main(void) {
  int i;

  /* ---- first boot, terms gate, setup, persistence -------------------- */
  reset_env();
  session_init();
  CHECK(!session_ready(), "first boot has no account database");
  CHECK(!session_logged_in(), "first boot is logged out");
  CHECK(call(SESSION_OP_STATUS, "", "", PID_APP) == 0, "STATUS 0 without account");
  CHECK(call(SESSION_OP_SETUP, "alice", "pass1234", PID_OOBE) == -35,
        "SETUP requires accepted terms");
  CHECK(call(SESSION_OP_ACCEPT_TERMS, "", "", PID_APP) == -5,
        "only console shell may accept terms");
  CHECK(call(SESSION_OP_ACCEPT_TERMS, "", "", PID_SHELL) == 0,
        "console shell accepts terms");
  CHECK(call(SESSION_OP_SETUP, "alice", "pass1234", PID_OOBE) == 0,
        "OOBE creates first account");
  CHECK(session_ready(), "database ready after setup");
  CHECK(session_logged_in(), "logged in after setup");
  CHECK(session_active_name(0, 0) == 0, "active_name null guard");
  CHECK(whoami_is("alice"), "WHOAMI reports alice");
  CHECK(state_of() == 6, "STATE = authenticated + ready");
  CHECK(g_file_present && g_file_size == 336u, "v2 database is 336 bytes");
  CHECK(g_file[0] == 0x4Eu && g_file[1] == 0x56u && g_file[2] == 0x53u &&
        g_file[3] == 0x55u, "database magic preserved");
  CHECK(g_file[4] == 2u && g_file[8] == 1u, "database v2 with one account");
  CHECK(g_launch_calls == 3, "desktop apps launched after setup");
  CHECK(call(SESSION_OP_SETUP, "another", "pass1234", PID_OOBE) == -2,
        "SETUP refused when database exists");

  /* ---- lock / unlock and attempt lockout ----------------------------- */
  CHECK(call(SESSION_OP_LOCK, "", "", PID_APP) == -5,
        "non-manager cannot lock session");
  g_kill_calls = 0;
  CHECK(call(SESSION_OP_LOCK, "", "", PID_MGR) == 0, "manager locks session");
  CHECK(session_locked(), "session reports locked");
  CHECK(!session_logged_in(), "locked session blocks ordinary apps");
  CHECK(state_of() == 14, "STATE = authenticated + ready + locked");
  CHECK(g_fileman_alive == 0 && g_kill_calls >= 1,
        "locking stops desktop apps");
  CHECK(call(SESSION_OP_LOCK, "", "", PID_MGR) == 0, "second LOCK is idempotent");
  CHECK(call(SESSION_OP_UNLOCK, "alice", "wrongpass", PID_MGR) == -1,
        "wrong unlock password rejected");
  for (i = 0; i < 4; i++) {
    CHECK(call(SESSION_OP_UNLOCK, "alice", "wrongpass", PID_MGR) == -1,
          "repeated wrong unlock counted");
  }
  CHECK(call(SESSION_OP_UNLOCK, "alice", "pass1234", PID_MGR) == -3,
        "fifth failure engages 30-second lockout");
  g_ticks += 2999u;
  CHECK(call(SESSION_OP_UNLOCK, "alice", "pass1234", PID_MGR) == -3,
        "lockout still active before 3000 ticks");
  g_ticks += 1u;
  g_launch_calls = 0;
  CHECK(call(SESSION_OP_UNLOCK, "alice", "pass1234", PID_MGR) == 0,
        "correct password unlocks after lockout expiry");
  CHECK(!session_locked() && session_logged_in(), "session unlocked");
  CHECK(state_of() == 6, "STATE unlocked again");
  CHECK(g_launch_calls == 3 && g_fileman_alive == 1,
        "unlock relaunches desktop apps");
  CHECK(call(SESSION_OP_UNLOCK, "alice", "pass1234", PID_MGR) == -2,
        "UNLOCK refused when not locked");

  /* ---- add users, duplicate/limit/invalid checks --------------------- */
  CHECK(call(SESSION_OP_ADD_USER, "bob", "bobpass", PID_APP) == -5,
        "non-manager cannot add user");
  CHECK(call(SESSION_OP_ADD_USER, "bob", "bobpass", PID_MGR) == 0,
        "add second user");
  CHECK(call(SESSION_OP_USER_COUNT, "", "", PID_MGR) == 2,
        "USER_COUNT reports 2");
  CHECK(call(SESSION_OP_USER_COUNT, "", "", PID_APP) == -5,
        "USER_COUNT gated to manager");
  {
    session_req_t q = make_req(SESSION_OP_USER_AT, "", "");
    q.pad = 1u;
    CHECK(session_handle(&q, PID_MGR) == 3 &&
          strcmp(q.username, "bob") == 0, "USER_AT(1) returns bob");
    q = make_req(SESSION_OP_USER_AT, "", "");
    q.pad = 9u;
    CHECK(session_handle(&q, PID_MGR) == -1, "USER_AT out of range rejected");
  }
  CHECK(call(SESSION_OP_ADD_USER, "bob", "otherpass", PID_MGR) == -24,
        "duplicate account refused");
  CHECK(call(SESSION_OP_ADD_USER, "a/b", "validpass", PID_MGR) == -21,
        "invalid account name refused");
  CHECK(call(SESSION_OP_ADD_USER, "short", "abc", PID_MGR) == -22,
        "short password refused");
  CHECK(call(SESSION_OP_ADD_USER, "carol", "carolpass", PID_MGR) == 0,
        "add third user");
  CHECK(call(SESSION_OP_ADD_USER, "dave", "davepass", PID_MGR) == 0,
        "add fourth user");
  CHECK(call(SESSION_OP_ADD_USER, "eve", "evepass", PID_MGR) == -23,
        "fifth account refused (max 4)");
  CHECK(call(SESSION_OP_USER_COUNT, "", "", PID_MGR) == 4,
        "USER_COUNT reports 4");

  /* ---- explicit switch user and login-based switch ------------------- */
  g_launch_calls = 0;
  CHECK(call(SESSION_OP_SWITCH, "", "", PID_MGR) == 0,
        "SWITCH locks and opens account chooser");
  CHECK(session_locked() && state_of() == 30,
        "STATE = authenticated + ready + locked + switching");
  CHECK(g_fileman_alive == 0, "switch stops desktop apps");
  CHECK(call(SESSION_OP_LOGIN, "bob", "wrongpass", PID_MGR) == -1,
        "wrong password for switch rejected");
  CHECK(call(SESSION_OP_LOGIN, "bob", "bobpass", PID_MGR) == 0,
        "LOGIN other account switches user");
  CHECK(whoami_is("bob") && session_logged_in() && !session_locked(),
        "active account became bob");
  CHECK(state_of() == 6, "STATE after switch");
  CHECK(g_launch_calls == 3 && g_fileman_alive == 1,
        "desktop launched for switched user");

  CHECK(call(SESSION_OP_LOCK, "", "", PID_MGR) == 0, "lock bob");
  g_launch_calls = 0;
  CHECK(call(SESSION_OP_LOGIN, "alice", "pass1234", PID_MGR) == 0,
        "LOGIN while locked switches to alice");
  CHECK(whoami_is("alice") && !session_locked() && session_logged_in(),
        "alice active after direct switch");
  CHECK(g_launch_calls == 3, "desktop relaunched after login switch");
  CHECK(call(SESSION_OP_LOCK, "", "", PID_MGR) == 0, "lock alice again");
  CHECK(call(SESSION_OP_ADD_USER, "frank", "frankpass", PID_MGR) == -5,
        "ADD_USER refused while locked");
  CHECK(call(SESSION_OP_UNLOCK, "alice", "pass1234", PID_MGR) == 0,
        "unlock alice after add-user refusal");

  /* ---- logout and persistence across a reboot ------------------------ */
  g_kill_calls = 0;
  CHECK(call(SESSION_OP_LOGOUT, "", "", PID_MGR) == 0, "logout");
  CHECK(!session_logged_in() && !session_locked(), "logged out");
  CHECK(state_of() == 4, "STATE = ready only after logout");
  CHECK(!whoami_is("alice"), "WHOAMI empty after logout");
  session_init();
  CHECK(session_ready(), "database reloads after simulated reboot");
  CHECK(call(SESSION_OP_LOGIN, "bob", "bobpass", PID_MGR) == 0,
        "persisted bob account logs in after reload");
  CHECK(call(SESSION_OP_USER_COUNT, "", "", PID_MGR) == 4,
        "persisted account count remains 4");
  CHECK(call(SESSION_OP_LOGIN, "alice", "pass1234", PID_MGR) == 0,
        "switching login from logged-in alice");
  CHECK(whoami_is("alice"), "alice active");

  /* ---- kernel helper wrappers --------------------------------------- */
  CHECK(session_lock_request() == 0 && session_locked(),
        "kernel lock helper locks");
  CHECK(session_switch_request() == 0 && session_locked(),
        "kernel switch helper keeps locked state");
  CHECK(session_logout_request() == 0 && !session_logged_in(),
        "kernel logout helper logs out");

  /* ---- legacy v1 record migration ----------------------------------- */
  reset_env();
  g_terms = 1;
  session_init();
  CHECK(call(SESSION_OP_SETUP, "legacy", "oldpass", PID_OOBE) == 0,
        "seed v2 record for migration fixture");
  {
    unsigned char saved[336];
    unsigned char legacy[88];

    memcpy(saved, g_file, sizeof(saved));
    memset(legacy, 0, sizeof(legacy));
    legacy[0] = 0x4Eu; legacy[1] = 0x56u; legacy[2] = 0x53u; legacy[3] = 0x55u;
    legacy[4] = 1u; /* v1 */
    memcpy(legacy + 8, saved + 16, 32);   /* username */
    memcpy(legacy + 40, saved + 48, 16);  /* salt */
    memcpy(legacy + 56, saved + 64, 32);  /* digest */
    reset_env();
    g_terms = 1;
    g_file_present = 1;
    g_file_size = sizeof(legacy);
    memcpy(g_file, legacy, sizeof(legacy));
    session_init();
    CHECK(session_ready(), "legacy v1 record is accepted");
    CHECK(g_file_size == 336u && g_file[4] == 2u && g_file[8] == 1u,
          "legacy record rewritten as v2");
    CHECK(strstr(g_log, "migrated to v2") != 0, "migration logged");
    CHECK(call(SESSION_OP_LOGIN, "legacy", "oldpass", PID_MGR) == 0,
          "migrated account password still verifies");
    CHECK(call(SESSION_OP_LOGIN, "legacy", "badpass", PID_MGR) == -1,
          "migrated account rejects wrong password");
  }

  /* ---- corrupted record falls back to first-boot setup --------------- */
  reset_env();
  g_terms = 1;
  g_file_present = 1;
  g_file_size = 50u;
  memset(g_file, 0xAA, 50u);
  session_init();
  CHECK(!session_ready(), "corrupted record is not accepted");
  CHECK(call(SESSION_OP_SETUP, "fresh", "freshpass", PID_OOBE) == 0,
        "setup can replace a corrupted record");
  CHECK(session_ready() && g_file_size == 336u,
        "fresh database written after corruption");

  /* ---- write failure and rollback ----------------------------------- */
  reset_env();
  g_terms = 1;
  session_init();
  CHECK(call(SESSION_OP_SETUP, "alice", "pass1234", PID_OOBE) == 0,
        "setup baseline for write-failure test");
  g_write_fail = 1;
  CHECK(call(SESSION_OP_ADD_USER, "bob", "bobpass", PID_MGR) == -27,
        "write failure propagated as -27");
  CHECK(call(SESSION_OP_USER_COUNT, "", "", PID_MGR) == 1,
        "failed add rolls back account count");
  g_write_fail = 0;
  g_mkdir_rc = -4;
  CHECK(call(SESSION_OP_ADD_USER, "bob", "bobpass", PID_MGR) == -32,
        "mkdir failure mapped to -32");
  g_mkdir_rc = 0;

  /* ---- live medium restrictions ------------------------------------- */
  reset_env();
  g_persistent = 0;
  session_init();
  CHECK(session_live(), "live medium detected");
  CHECK(state_of() == 3, "live STATE = live + authenticated");
  CHECK(whoami_is("root"), "live WHOAMI is root");
  CHECK(call(SESSION_OP_SETUP, "alice", "pass1234", PID_OOBE) == -4,
        "live refuses account setup");
  CHECK(call(SESSION_OP_LOCK, "", "", PID_MGR) == -4,
        "live refuses lock");
  CHECK(call(SESSION_OP_SWITCH, "", "", PID_MGR) == -4,
        "live refuses user switch");
  CHECK(call(SESSION_OP_LOGOUT, "", "", PID_MGR) == -4,
        "live refuses logout");
  CHECK(session_lock_request() == -4 && session_switch_request() == -4 &&
        session_logout_request() == -4, "live refuses kernel helpers too");
  CHECK(session_logged_in(), "live session remains usable");

  printf("session-selftest: %d checks, %d failures\n", checks, failures);
  return failures ? 1 : 0;
}
