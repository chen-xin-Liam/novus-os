#include "session.h"
#include "kernel.h"
#include "boot_menu.h"
#include "terms.h"
#include "sched.h"
#include "apps.h"
#include "nuc.h"
#include "shared_mem.h"
#include "../fs/vfs.h"
#include "novus/block.h"
#include "nvus_paths.h"
#include "../lib/novuslib_rs.h"
#include <stddef.h>

#define SESSION_MAGIC 0x5553564Eu
#define SESSION_VERSION 1u
#define SESSION_DB_VERSION 2u
#define SESSION_HASH_ROUNDS 1024u
#define SESSION_LOCK_TICKS 3000u
#define SESSION_MAX_FAILURES 5u

/* Legacy v1 single-account record (88 bytes) kept for migration. */
typedef struct __attribute__((packed)) {
  UINT32 magic;
  UINT32 version;
  char username[SESSION_NAME_MAX + 1u];
  UINT8 salt[16];
  UINT8 digest[32];
} session_record_t;

/* v2 account database: header + up to 4 accounts, 336 bytes total. */
typedef struct __attribute__((packed)) {
  UINT32 magic;
  UINT32 version;
  UINT32 count;
  UINT32 reserved;
} session_db_hdr_t;

typedef struct __attribute__((packed)) {
  char username[SESSION_NAME_MAX + 1u];
  UINT8 salt[16];
  UINT8 digest[32];
} session_user_t;

typedef struct __attribute__((packed)) {
  session_db_hdr_t hdr;
  session_user_t users[SESSION_MAX_USERS];
} session_db_t;

_Static_assert(sizeof(session_record_t) == 88u, "legacy session record drift");
_Static_assert(sizeof(session_user_t) == 80u, "session user entry drift");
_Static_assert(sizeof(session_db_t) == 336u, "session database size drift");

static session_db_t g_db;
static UINTN g_db_ready;
static int g_active = -1;
static UINTN g_logged_in;
static UINTN g_locked;
static UINTN g_switching;
static UINTN g_live;
static UINTN g_failures;
static UINT64 g_lock_until;
static UINT64 g_salt_counter;
static int text_equal(const char *a, const char *b);

static void desktop_start(void) {
#if CONFIG_NOVUS_SERVER
  /* Text-only edition: logging in drops straight to the console shell;
   * there is no desktop to launch (the only built-in app is nsh). */
  return;
#else
  UINT32 i;
  shared_mem_t *shm = shared_mem_get();
  for (i = 0; i < 3u; i++) {
    if (apps_launch(i) != 0) {
      kputs("[SESSION] desktop app launch failed\n");
    }
  }
  /* The Win32 samples are not auto-started: they live in /exe and are opened
   * from the shell like any other program, so a stock desktop boots the same
   * three shell apps every time. */
  if (shm->app_img_base != 0 && shm->app_img_size != 0 &&
      nuc_load((const void *)(UINTN)shm->app_img_base, shm->app_img_size, "demo") != 0) {
    kputs("[SESSION] staged app refused\n");
  }
#endif
}

#if !CONFIG_NOVUS_SERVER
static int desktop_app(const char *name) {
  return text_equal(name, "fileman") || text_equal(name, "taskman") ||
      text_equal(name, "settings") || text_equal(name, "netman") ||
      text_equal(name, "devmgmt") || text_equal(name, "demo") ||
      text_equal(name, "hello.exe") || text_equal(name, "tlsdemo.exe") ||
      text_equal(name, "msgdemo.exe") || text_equal(name, "fileio.exe") ||
      text_equal(name, "cpp98test.exe");
}
#endif

static void desktop_stop(void) {
#if CONFIG_NOVUS_SERVER
  return;
#else
  UINT32 i;
  for (i = 0; i < sched_task_count(); i++) {
    sched_info_t task;
    if (sched_task_info(i, &task) == 0 && task.state != TASK_EXITED &&
        desktop_app(task.name)) {
      (void)sched_kill(task.pid);
    }
  }
#endif
}

static int text_equal(const char *a, const char *b) {
  UINTN i = 0;
  while (a[i] != '\0' && a[i] == b[i]) i++;
  return a[i] == b[i];
}

static void derive(const UINT8 salt[16], const char *username,
                   const char *password, UINT8 out[32]) {
  UINT8 first[16 + SESSION_NAME_MAX + SESSION_PASS_MAX + 2u];
  UINTN n = 0;
  UINT32 i;
  /* Bind the initial digest to both the salt and username, then repeatedly
   * hash the prior digest with that same salt for the configured rounds.
   * Setup and login must use the same stored salt to derive matching digests. */
  memcpy(first + n, salt, 16); n += 16;
  while (*username != '\0') first[n++] = (UINT8)*username++;
  first[n++] = 0;
  while (*password != '\0') first[n++] = (UINT8)*password++;
  novus_rs_sha256(first, n, out);
  for (i = 0; i < SESSION_HASH_ROUNDS; i++) {
    UINT8 round[48];
    memcpy(round, out, 32);
    memcpy(round + 32, salt, 16);
    novus_rs_sha256(round, sizeof(round), out);
  }
  memset(first, 0, sizeof(first));
}

static void make_salt(UINT64 pid, UINT8 salt[16]) {
  UINT64 tsc;
  UINT32 lo;
  UINT32 hi;
  UINT8 seed[32];
  UINT8 digest[32];
  /* Mix the local clock, caller, counter, and scheduler ticks into a
   * 16-byte salt derived from SHA-256. These inputs add variation but do
   * not provide a hardware-backed entropy guarantee. */
  __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
  tsc = ((UINT64)hi << 32) | lo;
  memset(seed, 0, sizeof(seed));
  memcpy(seed, &tsc, sizeof(tsc));
  memcpy(seed + 8, &pid, sizeof(pid));
  memcpy(seed + 16, &g_salt_counter, sizeof(g_salt_counter));
  {
    UINT64 ticks = sched_ticks();
    memcpy(seed + 24, &ticks, sizeof(ticks));
  }
  g_salt_counter++;
  novus_rs_sha256(seed, sizeof(seed), digest);
  memcpy(salt, digest, 16);
  memset(seed, 0, sizeof(seed));
  memset(digest, 0, sizeof(digest));
}

static int user_name_ok(const char *name) {
  UINTN n = 0;
  UINTN i;

  while (n <= SESSION_NAME_MAX && name[n] != '\0') n++;
  if (n == 0 || n > SESSION_NAME_MAX) return 0;
  for (i = 0; i < n; i++) {
    UINT8 c = (UINT8)name[i];
    if (c < 0x20u || c == 0x7Fu || c == '/') return 0;
  }
  return 1;
}

static int db_valid(const session_db_t *db) {
  UINT32 i;

  if (db->hdr.magic != SESSION_MAGIC ||
      db->hdr.version != SESSION_DB_VERSION ||
      db->hdr.count == 0u || db->hdr.count > SESSION_MAX_USERS) {
    return 0;
  }
  for (i = 0; i < db->hdr.count; i++) {
    if (!user_name_ok(db->users[i].username)) return 0;
  }
  return 1;
}

/* Write the v2 database. Directory creation and error codes mirror the
 * v1 writer so existing wizards keep showing the same failure numbers. */
static int write_db(void) {
  vfs_fs_t *fs = vfs_root();

  if (fs == NULL) {
    return -24;
  }
  {
    int mrc = vfs_mkdir_path(fs, "/ProgramData/Security");

    if (mrc != 0) {
      switch (mrc) {
      case -2: return -30;
      case -3: return -31;
      case -4: return -32;
      default: return -33;
      }
    }
  }
  {
    int wrc = vfs_write_file(fs, NVUS_USERS_DB_FILE, &g_db, sizeof(g_db));

    if (wrc != 0) {
      switch (wrc) {
      case -2: return -29; /* the parent directory did not resolve */
      case -3: return -28; /* the file could not be created */
      case -4: return -27; /* the write came back short */
      default: return -27;
      }
    }
  }
  return 0;
}

/* Return 1 when a database was loaded, 0 when the file is absent, -1 when
 * the on-disk record is invalid. A legacy 88-byte v1 record is migrated in
 * memory and rewritten as v2 immediately. */
static int load_db(void) {
  vfs_fs_t *fs = vfs_root();
  UINT32 ino;
  UINT64 size = 0;
  UINT16 mode = 0;

  if (fs == NULL) return -1;
  ino = vfs_lookup_path(fs, NVUS_USERS_DB_FILE);
  if (ino == 0u) return 0;
  if (fs->stat == NULL || fs->stat(fs, ino, &size, &mode) != 0) return -1;
  if (size == sizeof(session_db_t)) {
    session_db_t db;

    if (vfs_read_file(fs, NVUS_USERS_DB_FILE, &db, sizeof(db)) != 0) return -1;
    if (!db_valid(&db)) return -1;
    g_db = db;
    g_db_ready = 1;
    return 1;
  }
  if (size == sizeof(session_record_t)) {
    session_record_t rec;

    if (vfs_read_file(fs, NVUS_USERS_DB_FILE, &rec, sizeof(rec)) != 0) return -1;
    if (rec.magic != SESSION_MAGIC || rec.version != SESSION_VERSION ||
        !user_name_ok(rec.username)) return -1;
    memset(&g_db, 0, sizeof(g_db));
    g_db.hdr.magic = SESSION_MAGIC;
    g_db.hdr.version = SESSION_DB_VERSION;
    g_db.hdr.count = 1u;
    g_db.hdr.reserved = 0u;
    memcpy(g_db.users[0].username, rec.username, sizeof(rec.username));
    memcpy(g_db.users[0].salt, rec.salt, sizeof(rec.salt));
    memcpy(g_db.users[0].digest, rec.digest, sizeof(rec.digest));
    g_db_ready = 1;
    if (write_db() != 0) {
      kputs("[SESSION] legacy account record kept in memory; v2 write failed\n");
    } else {
      kputs("[SESSION] legacy v1 account record migrated to v2\n");
    }
    return 1;
  }
  return -1;
}

void session_init(void) {
  g_db_ready = 0;
  g_logged_in = 0;
  g_locked = 0;
  g_switching = 0;
  g_active = -1;
  g_live = 0;
  g_failures = 0;
  g_lock_until = 0;
  memset(&g_db, 0, sizeof(g_db));

  /* Live medium: the root is an image in reserved pages, so an account
   * could not be stored across boots even if one were asked for. Mark the
   * session live and logged in now; the desktop itself is started later by
   * session_start_desktop() unless the boot menu chose the shell. */
  if (!vfs_root_persistent()) {
    g_live = 1;
    g_logged_in = 1;
    kputs("[SESSION] live session: no account required\n");
    return;
  }

  if (load_db() < 0) kputs("[SESSION] account record unavailable or invalid\n");
  else if (g_db_ready) {
    kputs("[SESSION] account database loaded; login required\n");
  } else {
    kputs("[SESSION] first boot; account setup required\n");
  }
}

/* Applications and protected syscalls are gated on this: a locked session is
 * still authenticated, but no ordinary app may run until it is unlocked. */
int session_logged_in(void) { return (g_logged_in != 0 && g_locked == 0) ? 1 : 0; }

int session_locked(void) { return g_locked != 0 ? 1 : 0; }

int session_live(void) { return g_live != 0; }

int session_ready(void) { return g_db_ready != 0; }

int session_active_name(char *out, UINTN cap) {
  const char *name = "";
  UINTN n = 0;

  if (out == NULL || cap == 0u) return 0;
  if (g_live) name = "root";
  else if ((g_logged_in || g_locked) && g_active >= 0 &&
           g_active < (int)g_db.hdr.count) {
    name = g_db.users[g_active].username;
  }
  while (name[n] != '\0' && n + 1u < cap) {
    out[n] = name[n];
    n++;
  }
  out[n] = '\0';
  return (int)n;
}

/* Start the desktop environment. Split out of session_init() so the boot
 * menu can decide between the desktop and a bare shell before anything is
 * launched. Safe to call once the session is live (or, on an installed
 * system, after the user has logged in and while not locked). */
void session_start_desktop(void) {
  if (g_live || (g_logged_in && !g_locked)) {
    desktop_start();
  }
}

/* A user name is any printable UTF-8 text that is not a path component
 * separator. The old ASCII-only rule made a Chinese or accented name
 * impossible even though the whole UI can render it. */
static int username_valid(const session_req_t *req) {
  UINTN i;
  if (req->name_len == 0 || req->name_len > SESSION_NAME_MAX ||
      req->username[req->name_len] != '\0') return 0;
  for (i = 0; i < req->name_len; i++) {
    UINT8 c = (UINT8)req->username[i];
    if (c < 0x20u || c == 0x7Fu || c == '/') return 0;
  }
  return 1;
}

static int password_valid(const session_req_t *req) {
  UINTN i;
  if (req->pass_len < 4 || req->pass_len > SESSION_PASS_MAX ||
      req->password[req->pass_len] != '\0') return 0;
  for (i = 0; i < req->pass_len; i++) if ((UINT8)req->password[i] < 0x20u) return 0;
  return 1;
}

static int db_find_user(const char *name) {
  UINT32 i;

  for (i = 0; i < g_db.hdr.count; i++) {
    if (text_equal(name, g_db.users[i].username)) return (int)i;
  }
  return -1;
}

static int db_verify_user(int idx, const session_req_t *req) {
  UINT8 digest[32];
  UINT8 diff = 0;
  UINTN i;

  derive(g_db.users[idx].salt, req->username, req->password, digest);
  /* Accumulate every byte difference before branching, avoiding an
   * early-exit comparison of the stored and freshly derived digests. */
  for (i = 0; i < sizeof(digest); i++) {
    diff |= digest[i] ^ g_db.users[idx].digest[i];
  }
  memset(digest, 0, sizeof(digest));
  return diff == 0;
}

static int auth_failed(void) {
  g_failures++;
  kputs("[SESSION] authentication rejected\n");
  if (g_failures >= SESSION_MAX_FAILURES) {
    g_lock_until = sched_ticks() + SESSION_LOCK_TICKS;
    g_failures = 0;
    kputs("[SESSION] too many attempts; locked for 30 seconds\n");
  }
  return -1;
}

static int do_lock(UINTN switching) {
  if (g_live) return -4;
  if (!g_logged_in || g_active < 0 || g_active >= (int)g_db.hdr.count) return -2;
  if (g_locked && g_switching == switching) return 0;
  {
    UINTN was_locked = g_locked;

    g_locked = 1;
    g_switching = switching ? 1u : 0u;
    if (!was_locked) desktop_stop();
  }
  kputs(switching ? "[SESSION] switching user; desktop paused\n"
                  : "[SESSION] session locked\n");
  return 0;
}

static int do_logout(void) {
  if (g_live) return -4;
  g_logged_in = 0;
  g_locked = 0;
  g_switching = 0;
  g_active = -1;
  g_failures = 0;
  g_lock_until = 0;
  desktop_stop();
  kputs("[SESSION] user logged out\n");
  return 0;
}

int session_lock_request(void) { return do_lock(0u); }
int session_switch_request(void) { return do_lock(1u); }
int session_logout_request(void) { return do_logout(); }

int session_handle(session_req_t *req, UINT64 caller_pid) {
  task_t *manager;
  int idx;

  if (req == NULL) return -1;
  if (req->op == SESSION_OP_STATUS) return g_db_ready ? 1 : 0;
  if (req->op == SESSION_OP_STATE) {
    return (g_live ? 1 : 0) | (g_logged_in ? 2 : 0) |
           (g_db_ready ? 4 : 0) | (g_locked ? 8 : 0) |
           (g_switching ? 16 : 0);
  }
  if (req->op == SESSION_OP_ACCEPT_TERMS) {
    /* The text console shell presents the Terms of Use when creating the
     * first account (the sysinfo IPC service is not built in text-only
     * editions). Only the console shell itself may record acceptance. */
    task_t *shell = g_console_session ? sched_find_name("nsh") : NULL;
    if (shell == NULL || shell->pid != caller_pid) {
      return -5;
    }
    terms_accept();
    return 0;
  }
  if (req->op == SESSION_OP_WHOAMI) {
    UINTN n = 0u;
    const char *name = "";

    if (g_live) name = "root";
    else if ((g_logged_in || g_locked) && g_active >= 0 &&
             g_active < (int)g_db.hdr.count) {
      name = g_db.users[g_active].username;
    }
    while (name[n] != '\0' && n < SESSION_NAME_MAX) {
      req->username[n] = name[n];
      n++;
    }
    req->username[n] = '\0';
    req->name_len = (UINT8)n;
    return (int)n;
  }
  /* Mutating session operations are accepted only from the named session
   * manager task; STATUS is intentionally handled before this gate.
   * That leaves status reads available without granting state changes.
   * First boot is the one exception: the desktop does not exist yet, so
   * `oobe` runs in its place and must be allowed to create the account.
   * It may only do SETUP -- login/logout stay with the session task so an
   * ordinary app cannot flip the logged-in flag.
   * The text console shell is the only login surface on a text-only
   * system (server edition / no-desktop boot): it may log in, log out
   * and create the first account, the same rights oobe has. */
  manager = sched_find_name("session");
  if (manager == NULL || manager->pid != caller_pid) {
    task_t *oobe = sched_find_name("oobe");
    task_t *shell = g_console_session ? sched_find_name("nsh") : NULL;
    int shell_ok = (shell != NULL && shell->pid == caller_pid &&
                    (req->op == SESSION_OP_SETUP || req->op == SESSION_OP_LOGIN ||
                     req->op == SESSION_OP_LOGOUT));
    if ((oobe == NULL || oobe->pid != caller_pid ||
         req->op != SESSION_OP_SETUP) && !shell_ok) return -5;
  }
  if (req->op == SESSION_OP_LOGOUT) return do_logout();
  if (req->op == SESSION_OP_LOCK) return do_lock(0u);
  if (req->op == SESSION_OP_SWITCH) return do_lock(1u);
  if (req->op == SESSION_OP_USER_COUNT) return (int)g_db.hdr.count;
  if (req->op == SESSION_OP_USER_AT) {
    UINTN n = 0u;
    const char *name;

    if (req->pad >= g_db.hdr.count) return -1;
    name = g_db.users[req->pad].username;
    memset(req->username, 0, sizeof(req->username));
    while (name[n] != '\0' && n < SESSION_NAME_MAX) {
      req->username[n] = name[n];
      n++;
    }
    req->username[n] = '\0';
    req->name_len = (UINT8)n;
    return (int)n;
  }
  if (req->op == SESSION_OP_ADD_USER) {
    /* Adding accounts requires an active, unlocked session. */
    if (g_live) return -4;
    if (!g_db_ready) return -2;
    if (!g_logged_in || g_locked) return -5;
  }
  if (req->op == SESSION_OP_UNLOCK) {
    if (g_live) return -4;
    if (!g_db_ready || !g_logged_in || !g_locked ||
        g_active < 0 || g_active >= (int)g_db.hdr.count) return -2;
  }
  if (!username_valid(req)) {
    kputs("[SESSION] refused: the name is not acceptable\n");
    return -21;
  }
  if (!password_valid(req)) {
    kputs("[SESSION] refused: the password is not acceptable\n");
    return -22;
  }
  if (req->op == SESSION_OP_SETUP) {
    if (g_db_ready) return -2;
    if (!vfs_root_persistent()) return -4;
    /* First-boot account creation requires accepting the Terms of Use. */
    if (!terms_accepted()) {
      kputs("[SESSION] refused: terms not accepted\n");
      return -35;
    }
    memset(&g_db, 0, sizeof(g_db));
    g_db.hdr.magic = SESSION_MAGIC;
    g_db.hdr.version = SESSION_DB_VERSION;
    g_db.hdr.count = 1u;
    g_db.hdr.reserved = 0u;
    memcpy(g_db.users[0].username, req->username, req->name_len + 1u);
    make_salt(caller_pid, g_db.users[0].salt);
    derive(g_db.users[0].salt, req->username, req->password,
           g_db.users[0].digest);
    {
      int wrc = write_db();
      if (wrc != 0) {
        memset(&g_db, 0, sizeof(g_db));
        return wrc;
      }
    }
    g_db_ready = 1;
    g_active = 0;
    g_logged_in = 1;
    g_locked = 0;
    g_switching = 0;
    g_failures = 0;
    desktop_start();
    kputs("[SESSION] account created; password stored as salted hash\n");
    return 0;
  }
  if (req->op == SESSION_OP_ADD_USER) {
    if (g_db.hdr.count >= SESSION_MAX_USERS) return -23;
    if (db_find_user(req->username) >= 0) return -24;
    idx = (int)g_db.hdr.count;
    memcpy(g_db.users[idx].username, req->username, req->name_len + 1u);
    make_salt(caller_pid, g_db.users[idx].salt);
    derive(g_db.users[idx].salt, req->username, req->password,
           g_db.users[idx].digest);
    g_db.hdr.count++;
    {
      int wrc = write_db();
      if (wrc != 0) {
        memset(&g_db.users[idx], 0, sizeof(g_db.users[idx]));
        g_db.hdr.count--;
        return wrc;
      }
    }
    kputs("[SESSION] account added\n");
    return 0;
  }
  if (req->op == SESSION_OP_UNLOCK) {
    if (sched_ticks() < g_lock_until) return -3;
    if (!text_equal(req->username, g_db.users[g_active].username)) {
      kputs("[SESSION] unlock rejected: account name mismatch\n");
      return auth_failed();
    }
    if (!db_verify_user(g_active, req)) {
      kputs("[SESSION] unlock rejected: digest, pass_len=");
      kputs_dec(req->pass_len);
      kputs("\n");
      return auth_failed();
    }
    g_locked = 0;
    g_switching = 0;
    g_failures = 0;
    g_lock_until = 0;
    desktop_start();
    kputs("[SESSION] session unlocked\n");
    return 0;
  }
  if (req->op != SESSION_OP_LOGIN || !g_db_ready) return -2;
  if (sched_ticks() < g_lock_until) return -3;
  idx = db_find_user(req->username);
  if (idx < 0) {
    kputs("[SESSION] login rejected: unknown account, name typed=");
    kputs_dec(req->name_len);
    kputs("\n");
    return auth_failed();
  }
  if (!db_verify_user(idx, req)) {
    kputs("[SESSION] login rejected: digest, pass_len=");
    kputs_dec(req->pass_len);
    kputs("\n");
    return auth_failed();
  }
  {
    int was_logged = g_logged_in != 0;
    int was_locked = g_locked != 0;
    int old_active = g_active;

    g_active = idx;
    g_logged_in = 1;
    g_locked = 0;
    g_switching = 0;
    g_failures = 0;
    g_lock_until = 0;
    if (!(was_logged && !was_locked && old_active == idx)) {
      if (was_logged && !was_locked && old_active != idx) desktop_stop();
      desktop_start();
    }
  }
  kputs("[SESSION] login accepted\n");
  return 0;
}

int session_power_allowed(UINT64 caller_pid) {
  task_t *manager = sched_find_name("session");
  return (g_logged_in && !g_locked) ||
         (manager != NULL && manager->pid == caller_pid);
}
